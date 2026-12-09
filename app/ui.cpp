// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui.h"
#include "ac4audio.h"
#include "ui_common.h"

#include "font_roboto.h"
#include "imgui.h"
#include "imgui_impl_opengl3.h"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <ctime>

namespace tv {

using namespace uic;

namespace {

// transport icons drawn as shapes (the interface font has no media symbols)
enum Icon { I_REWIND, I_PLAY, I_PAUSE, I_FORWARD };
bool icon_button(const char* id, Icon kind) {
    const float fh = ImGui::GetFrameHeight();
    const bool pressed = ImGui::Button(id, ImVec2(fh * 1.5f, fh));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    const ImVec2 c((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
    const float h = fh * 0.24f, w = h * 1.5f;
    auto left = [&](float x0) { dl->AddTriangleFilled(ImVec2(x0, c.y), ImVec2(x0 + w, c.y - h), ImVec2(x0 + w, c.y + h), kText); };
    auto right = [&](float x0) { dl->AddTriangleFilled(ImVec2(x0 + w, c.y), ImVec2(x0, c.y + h), ImVec2(x0, c.y - h), kText); };
    switch (kind) {
        case I_REWIND: left(c.x - w); left(c.x); break;
        case I_FORWARD: right(c.x - w); right(c.x); break;
        case I_PLAY: right(c.x - w * 0.45f); break;
        case I_PAUSE: {
            const float bw = h * 0.5f, gap = h * 0.55f;
            dl->AddRectFilled(ImVec2(c.x - gap * 0.5f - bw, c.y - h), ImVec2(c.x - gap * 0.5f, c.y + h), kText);
            dl->AddRectFilled(ImVec2(c.x + gap * 0.5f, c.y - h), ImVec2(c.x + gap * 0.5f + bw, c.y + h), kText);
            break;
        }
    }
    return pressed;
}

}  // namespace

Ui::Ui(AppCtx& c) : c_(c) {
    captions_on_ = c.settings->captions;
    scan_first_ = c.settings->scan_first;
    scan_last_ = c.settings->scan_last;
}

// ===========================================================================
bool Ui::fonts_need_rebuild(float s, float fb) const {
    return std::fabs(s - scale_) > 0.01f || std::fabs(fb - fb_scale_) > 0.01f;
}

void Ui::build_fonts(float s, float fb) {
    scale_ = s;
    fb_scale_ = fb;
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    static const ImWchar ranges[] = {0x0020, 0x00FF, 0x2010, 0x2027, 0x2190, 0x2193, 0x25B6, 0x25B6, 0};
    ImFontConfig cfg;
    cfg.FontDataOwnedByAtlas = false;
    cfg.OversampleH = fb >= 1.5f ? 1 : 2;
    auto add = [&](float px) {
        return io.Fonts->AddFontFromMemoryTTF((void*)roboto_medium_data, (int)roboto_medium_size, px * s * fb, &cfg,
                                              ranges);
    };
    f_body_ = add(19);  // first font = default
    f_small_ = add(15);
    f_medium_ = add(24);
    f_large_ = add(36);
    f_huge_ = add(64);
    io.Fonts->Build();
    ImGui_ImplOpenGL3_DestroyFontsTexture();
    ImGui_ImplOpenGL3_CreateFontsTexture();
    ImGuiStyle st;
    ImGui::StyleColorsDark(&st);
    st.WindowRounding = 12;
    st.ChildRounding = 8;
    st.FrameRounding = 6;
    st.GrabRounding = 6;
    st.PopupRounding = 8;
    st.TabRounding = 6;
    st.WindowBorderSize = 0;
    st.WindowPadding = ImVec2(16, 14);
    st.FramePadding = ImVec2(10, 6);
    st.ItemSpacing = ImVec2(10, 8);
    st.ScrollbarSize = 14;
    ImVec4* cl = st.Colors;
    cl[ImGuiCol_WindowBg] = ImVec4(0.055f, 0.065f, 0.085f, 0.92f);
    cl[ImGuiCol_PopupBg] = ImVec4(0.07f, 0.08f, 0.10f, 0.97f);
    cl[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    cl[ImGuiCol_Button] = ImVec4(0.17f, 0.21f, 0.28f, 1);
    cl[ImGuiCol_ButtonHovered] = ImVec4(0.24f, 0.42f, 0.70f, 1);
    cl[ImGuiCol_ButtonActive] = ImVec4(0.28f, 0.55f, 0.95f, 1);
    cl[ImGuiCol_Header] = ImVec4(0.20f, 0.36f, 0.62f, 0.85f);
    cl[ImGuiCol_HeaderHovered] = ImVec4(0.24f, 0.42f, 0.70f, 0.85f);
    cl[ImGuiCol_HeaderActive] = ImVec4(0.28f, 0.55f, 0.95f, 1);
    cl[ImGuiCol_FrameBg] = ImVec4(0.13f, 0.16f, 0.21f, 1);
    cl[ImGuiCol_FrameBgHovered] = ImVec4(0.18f, 0.23f, 0.31f, 1);
    cl[ImGuiCol_SliderGrab] = col4(kAccent);
    cl[ImGuiCol_SliderGrabActive] = ImVec4(0.5f, 0.75f, 1, 1);
    cl[ImGuiCol_CheckMark] = col4(kAccent);
    cl[ImGuiCol_PlotHistogram] = col4(kAccent);
    cl[ImGuiCol_PlotLines] = col4(kAccent);
    cl[ImGuiCol_Tab] = ImVec4(0.13f, 0.16f, 0.21f, 1);
    cl[ImGuiCol_TabHovered] = ImVec4(0.24f, 0.42f, 0.70f, 1);
    cl[ImGuiCol_TabSelected] = ImVec4(0.20f, 0.36f, 0.62f, 1);
    cl[ImGuiCol_TableHeaderBg] = ImVec4(0.12f, 0.14f, 0.19f, 1);
    cl[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.03f);
    cl[ImGuiCol_TitleBg] = ImVec4(0.08f, 0.10f, 0.13f, 0.95f);
    cl[ImGuiCol_TitleBgActive] = ImVec4(0.12f, 0.20f, 0.33f, 0.97f);
    cl[ImGuiCol_TitleBgCollapsed] = ImVec4(0.08f, 0.10f, 0.13f, 0.80f);
    cl[ImGuiCol_Border] = ImVec4(0.30f, 0.36f, 0.45f, 0.55f);
    cl[ImGuiCol_ResizeGrip] = ImVec4(0.28f, 0.55f, 0.95f, 0.25f);
    st.ScaleAllSizes(s);
    ImGui::GetStyle() = st;
}

// ===========================================================================
int64_t Ui::now() const { return now_unix(); }

std::string Ui::channel_label(const Channel& c) const { return c.number() + "  " + c.name; }

bool Ui::now_next(const Channel& c, Event* cur, Event* nxt) const {
    return c_.guide->now_next(c.key(), now(), cur, nxt);
}

void Ui::toast(const std::string& s, double secs) {
    toasts_.push_back({s, now_s() + secs});
    while (toasts_.size() > 4) toasts_.pop_front();
}

void Ui::show_osd(double secs) { osd_until_ = now_s() + (secs < 0 ? c_.settings->osd_seconds : secs); }

void Ui::apply_player_settings() {
    Player& p = *c_.player;
    p.set_volume(c_.settings->volume);
    p.set_mute(c_.settings->muted);
    p.set_option("hwdec", c_.settings->hwdec);
    p.set_aspect(c_.settings->aspect);
    p.set_live_buffer(c_.settings->timeshift_minutes, cache_dir());
}

void Ui::start() {
    apply_player_settings();
    if (c_.settings->diag_open) {
        c_.settings->diag_open = false;
        diag_show(true);
    }
    Channel ch;
    if (!c_.settings->last_channel.empty() && c_.channels->find(c_.settings->last_channel, ch)) tune(ch);
    else if (c_.channels->size() > 0) channel_step(0);
    if (!c_.tuner_error.empty()) toast(c_.tuner_error, 8);
}

void Ui::command(const std::string& cmd) {
    char a[64] = {0};
    int x = 0, y = 0;
    if (sscanf(cmd.c_str(), "scan %d %d", &x, &y) == 2) {
        open_panel(P_SCAN);
        scan_first_ = x;
        scan_last_ = y;
        c_.player->stop();
        live_playing_ = false;
        c_.engine->start_scan(x, y);
    } else if (sscanf(cmd.c_str(), "panel %63s", a) == 1) {
        std::string p = a;
        Panel np = p == "scan" ? P_SCAN : p == "guide" ? P_GUIDE : p == "channels" ? P_CHANNELS
                 : p == "settings" ? P_SETTINGS : p == "recordings" ? P_RECORDINGS : p == "help" ? P_HELP : P_NONE;
        if (np == P_NONE) panel_ = P_NONE;
        else if (panel_ != np) open_panel(np);
    } else if (sscanf(cmd.c_str(), "tune %d.%d", &x, &y) == 2) {
        Channel ch;
        if (c_.channels->find_number(x, y, ch)) tune(ch);
    } else if (sscanf(cmd.c_str(), "settab %d", &x) == 1) {
        if (panel_ != P_SETTINGS) open_panel(P_SETTINGS);
        set_tab_force_ = x;
    } else if (sscanf(cmd.c_str(), "diag tab %d", &x) == 1) {
        diag_show(true);
        diag_tab_force_ = std::max(0, std::min((int)DT_COUNT - 1, x));
    } else if (cmd == "diag on" || cmd == "diag") {
        diag_show(true);
    } else if (cmd == "diag off") {
        diag_show(false);
    } else if (sscanf(cmd.c_str(), "diag scroll %d", &x) == 1) {
        diag_scroll_req_ = (float)x;
    } else if (cmd == "diag freeze") {
        diag_freeze_ = true;
    } else if (sscanf(cmd.c_str(), "diag size %d %d", &x, &y) == 2) {
        c_.settings->diag_w = x * scale_;
        c_.settings->diag_h = y * scale_;
        c_.settings->diag_x = ImGui::GetIO().DisplaySize.x - c_.settings->diag_w - 8 * scale_;
        c_.settings->diag_y = 8 * scale_;
        if (diag_open_) {  // reopen so the new geometry applies
            diag_show(false);
            diag_show(true);
        }
    } else if (sscanf(cmd.c_str(), "inspect %d", &x) == 1) {
        inspect(x);
    } else if (cmd == "endinspect") {
        end_inspect();
    } else if (cmd.rfind("report ", 0) == 0) {
        std::string where;
        diag_save_report(cmd.substr(7), &where);
    } else if (sscanf(cmd.c_str(), "scanrf %d", &x) == 1) {
        open_panel(P_SCAN);
        c_.player->stop();
        live_playing_ = false;
        c_.engine->start_scan(std::vector<int>{x}, scan_keep_);
    } else if (cmd == "rescan") {
        std::vector<int> rfs;
        for (auto& c : c_.channels->all())
            if (std::find(rfs.begin(), rfs.end(), c.rf) == rfs.end()) rfs.push_back(c.rf);
        std::sort(rfs.begin(), rfs.end());
        if (panel_ != P_SCAN) open_panel(P_SCAN);
        scan_mode_ = 1;
        c_.player->stop();
        live_playing_ = false;
        c_.engine->start_scan(rfs, true);
    } else if (sscanf(cmd.c_str(), "scanmode %d", &x) == 1) {
        if (panel_ != P_SCAN) open_panel(P_SCAN);
        scan_mode_ = std::max(0, std::min(2, x));
        scan_keep_ = scan_mode_ != 0;
    } else if (cmd == "osd") {
        show_osd(30);
    } else if (cmd == "mouse") {
        on_mouse_activity();
        mouse_until_ = now_s() + 30;
    }
}

float Ui::top_inset() const {
    // Full screen on a MacBook with a camera housing: keep what sits at the
    // top centre clear of it, in case the window reaches up beside it
    // (37-38 points on the 14- and 16-inch models).
    return c_.is_fullscreen && c_.is_fullscreen() ? 40.0f : 0.0f;
}

bool Ui::wants_cursor() const { return panel_ != P_NONE || now_s() < mouse_until_ || c_.channels->size() == 0; }

// ===========================================================================
// actions
void Ui::tune(const Channel& ch, bool osd) {
    if (!file_playing_.empty()) file_playing_.clear();
    std::string why;
    if (!c_.engine->watch(ch, &why)) {
        toast(why, 5);
        return;
    }
    c_.player->stop();
    live_playing_ = false;
    tuned_at_ = now_s();
    want_audio_track_ = -1;
    last_key_ = ch.key();
    if (osd) show_osd();
}

void Ui::channel_step(int dir) {
    Channel cur = c_.engine->current(), nx;
    std::string from = c_.engine->watching() ? cur.key() : c_.settings->last_channel;
    if (c_.channels->next(from, dir, nx)) tune(nx);
}

void Ui::previous_channel() {
    Channel ch;
    if (!c_.settings->prev_channel.empty() && c_.channels->find(c_.settings->prev_channel, ch)) tune(ch);
}

void Ui::commit_number() {
    std::string n = number_;
    number_.clear();
    if (n.empty()) return;
    int major = 0, minor = -1;
    size_t dot = n.find('.');
    if (dot != std::string::npos) {
        major = atoi(n.substr(0, dot).c_str());
        if (dot + 1 < n.size()) minor = atoi(n.substr(dot + 1).c_str());
    } else {
        major = atoi(n.c_str());
    }
    if (inspecting_) {
        if (major >= 2 && major <= 69) inspect(major);
        else toast("RF channels are 2 to 69");
        return;
    }
    Channel ch;
    if (c_.channels->find_number(major, minor, ch)) tune(ch);
    else toast("Channel " + n + " not found");
}

void Ui::toggle_captions() {
    captions_on_ = !captions_on_;
    c_.settings->captions = captions_on_;
    PlayerState st = c_.player->state();
    int sid = 0;
    for (auto& t : st.tracks)
        if (t.type == "sub") {
            sid = t.id;
            break;
        }
    if (!captions_on_) {
        c_.player->select_sub(0);
        toast("Captions off");
    } else if (sid) {
        c_.player->select_sub(sid);
        toast("Captions on");
    } else {
        toast("Captions on (none received yet)");
    }
}

void Ui::cycle_audio() {
    PlayerState st = c_.player->state();
    std::vector<Track> a;
    for (auto& t : st.tracks)
        if (t.type == "audio") a.push_back(t);
    if (a.size() < 2) {
        toast(a.empty() ? "No audio" : "Only one audio track");
        return;
    }
    size_t cur = 0;
    for (size_t i = 0; i < a.size(); i++)
        if (a[i].selected) cur = i;
    const Track& n = a[(cur + 1) % a.size()];
    c_.player->select_audio(n.id);
    want_audio_track_ = n.id;
    char b[128];
    snprintf(b, sizeof b, "Audio %zu/%zu: %s %s", (cur + 1) % a.size() + 1, a.size(),
             n.lang.empty() ? "" : lang_name(n.lang).c_str(), n.codec.c_str());
    toast(b);
}

void Ui::skip(double secs) {
    PlayerState st = c_.player->state();
    if (!file_playing_.empty()) {
        c_.player->seek(secs, true);
        return;
    }
    if (!st.live || st.cache_end <= st.buf_start) return;
    if (secs > 0 && st.behind() < 2.0) {
        toast("Already live", 1.2);
        return;
    }
    if (secs < 0 && st.time_pos - st.buf_start < 1.0) {
        toast("Start of the pause buffer", 1.5);
        return;
    }
    c_.player->seek_live(secs);
    show_osd();
}

void Ui::toggle_record() {
    RecState r = c_.engine->recording();
    if (r.active) {
        if (r.schedule_id) {
            Recording s;
            if (c_.schedule->find(r.schedule_id, s)) {
                s.state = "done";
                s.path = r.path;
                c_.schedule->update(s);
                c_.schedule->save();
            }
        }
        c_.engine->stop_recording();
        return;
    }
    if (!c_.engine->watching()) {
        toast("Tune a channel first");
        return;
    }
    Event cur;
    std::string title;
    if (now_next(c_.engine->current(), &cur, nullptr) && !cur.title.empty()) title = cur.title;
    std::string err;
    if (!c_.engine->start_recording(title, 0, &err)) toast(err);
}

void Ui::set_volume(double v) {
    v = std::max(0.0, std::min(130.0, v));
    c_.settings->volume = v;
    c_.player->set_volume(v);
    if (c_.settings->muted) toggle_mute();
    char b[32];
    snprintf(b, sizeof b, "Volume %d%%", (int)std::lround(v));
    toast(b, 1.2);
}

void Ui::toggle_mute() {
    c_.settings->muted = !c_.settings->muted;
    c_.player->set_mute(c_.settings->muted);
    toast(c_.settings->muted ? "Muted" : "Sound on", 1.2);
}

void Ui::play_recording(const std::string& path) {
    inspecting_ = false;
    file_playing_ = path;
    live_playing_ = false;
    c_.player->play_file(path);
    panel_ = P_NONE;
    show_osd(4);
}

void Ui::back_to_live() {
    if (file_playing_.empty()) return;
    file_playing_.clear();
    c_.player->stop();
    Channel ch;
    if (c_.engine->watching()) ch = c_.engine->current();
    else if (!c_.channels->find(c_.settings->last_channel, ch)) return;
    tune(ch);
}

void Ui::open_panel(Panel p) {
    if (panel_ == p) {
        panel_ = P_NONE;
        return;
    }
    panel_ = p;
    if (p == P_CHANNELS) {
        auto v = c_.channels->visible();
        list_sel_ = 0;
        for (size_t i = 0; i < v.size(); i++)
            if (v[i].key() == c_.settings->last_channel) list_sel_ = (int)i;
        list_scroll_ = true;
    } else if (p == P_GUIDE) {
        auto v = c_.channels->visible();
        g_row_ = 0;
        for (size_t i = 0; i < v.size(); i++)
            if (v[i].key() == c_.settings->last_channel) g_row_ = (int)i;
        g_row0_ = std::max(0, g_row_ - 2);
        g_t0_ = now() / 1800 * 1800;
        g_focus_ = now();
        g_popup_ = false;
    } else if (p == P_SETTINGS) {
        edit_ = *c_.settings;
        edit_dirty_ = false;
    } else if (p == P_RECORDINGS) {
        refresh_recordings();
    } else if (p == P_SCAN) {
        scan_first_ = c_.settings->scan_first;
        scan_last_ = c_.settings->scan_last;
    }
}

// ===========================================================================
// input
void Ui::on_key(const SDL_KeyboardEvent& e) {
    const SDL_Keycode k = e.keysym.sym;
    const bool cmd = (e.keysym.mod & (KMOD_GUI | KMOD_CTRL)) != 0;
    mouse_until_ = 0;
    // interface size, everywhere: Cmd + = / - / 0
    if (cmd && (k == SDLK_EQUALS || k == SDLK_PLUS || k == SDLK_KP_PLUS)) {
        set_ui_size(c_.settings->ui_scale + 0.1);
        return;
    }
    if (cmd && (k == SDLK_MINUS || k == SDLK_KP_MINUS)) {
        set_ui_size(c_.settings->ui_scale - 0.1);
        return;
    }
    if (cmd && (k == SDLK_0 || k == SDLK_KP_0)) {
        set_ui_size(1.0);
        return;
    }
    // panel-specific navigation first
    if (g_popup_) {
        if (k == SDLK_ESCAPE) g_popup_ = false;
        else if (k == SDLK_RETURN || k == SDLK_KP_ENTER) guide_activate(false);
        else if (k == SDLK_r) guide_activate(true);
        return;
    }
    if (panel_ == P_CHANNELS) {
        auto v = c_.channels->visible();
        const int n = (int)v.size();
        if (k == SDLK_UP && n) list_sel_ = (list_sel_ + n - 1) % n, list_scroll_ = true;
        else if (k == SDLK_DOWN && n) list_sel_ = (list_sel_ + 1) % n, list_scroll_ = true;
        else if (k == SDLK_PAGEUP && n) list_sel_ = std::max(0, list_sel_ - 8), list_scroll_ = true;
        else if (k == SDLK_PAGEDOWN && n) list_sel_ = std::min(n - 1, list_sel_ + 8), list_scroll_ = true;
        else if ((k == SDLK_RETURN || k == SDLK_KP_ENTER) && list_sel_ < n) {
            tune(v[list_sel_]);
            panel_ = P_NONE;
        } else if ((k == SDLK_ASTERISK || k == SDLK_KP_MULTIPLY || (k == SDLK_8 && (e.keysym.mod & KMOD_SHIFT))) &&
                   list_sel_ < n) {
            Channel c = v[list_sel_];
            c.favorite = !c.favorite;
            c_.channels->update(c);
            c_.channels->save();
        } else if (k == SDLK_ESCAPE || k == SDLK_l || k == SDLK_TAB) panel_ = P_NONE;
        else if (k == SDLK_g) open_panel(P_GUIDE);
        return;
    }
    if (panel_ == P_GUIDE) {
        if (k == SDLK_UP) guide_move(-1, 0);
        else if (k == SDLK_DOWN) guide_move(1, 0);
        else if (k == SDLK_LEFT) guide_move(0, -1);
        else if (k == SDLK_RIGHT) guide_move(0, 1);
        else if (k == SDLK_PAGEUP) guide_move(-6, 0);
        else if (k == SDLK_PAGEDOWN) guide_move(6, 0);
        else if (k == SDLK_RETURN || k == SDLK_KP_ENTER) {
            auto v = c_.channels->visible();
            if (g_row_ < (int)v.size()) {
                auto ev = c_.guide->events(v[g_row_].key(), g_focus_, g_focus_ + 1);
                if (!ev.empty()) {
                    g_pop_ch_ = v[g_row_];
                    g_pop_ev_ = ev[0];
                    g_popup_ = true;
                } else {
                    tune(v[g_row_]);
                    panel_ = P_NONE;
                }
            }
        } else if (k == SDLK_r) guide_activate(true);
        else if (k == SDLK_ESCAPE || k == SDLK_g) panel_ = P_NONE;
        else if (k == SDLK_l) open_panel(P_CHANNELS);
        return;
    }
    if (panel_ == P_RECORDINGS) {
        recordings_key(k);
        return;
    }
    if (panel_ == P_SETTINGS || panel_ == P_SCAN || panel_ == P_HELP) {
        if (k == SDLK_ESCAPE) panel_ = P_NONE;
        else if (panel_ == P_SCAN && k == SDLK_d) diag_show(!diag_open_);
        else if (panel_ == P_HELP && (k == SDLK_h || k == SDLK_F1)) panel_ = P_NONE;
        return;
    }
    // global
    if (k == SDLK_d && !cmd) {
        diag_show(!diag_open_);
        return;
    }
    if (inspecting_ && number_.empty()) {
        // inspecting an RF channel: Up / Down step through the RF channels
        if (k == SDLK_UP || k == SDLK_PAGEUP) {
            inspect(inspect_rf_ + 1);
            return;
        }
        if (k == SDLK_DOWN || k == SDLK_PAGEDOWN) {
            inspect(inspect_rf_ - 1);
            return;
        }
        if (k == SDLK_ESCAPE) {
            end_inspect();
            return;
        }
    }
    if (cmd && k == SDLK_COMMA) {
        open_panel(P_SETTINGS);
        return;
    }
    if (cmd && k == SDLK_q) {
        if (c_.quit) c_.quit();
        return;
    }
    if (cmd && k == SDLK_f) {
        c_.set_fullscreen(!c_.is_fullscreen());
        return;
    }
    if ((k >= SDLK_0 && k <= SDLK_9) || (k >= SDLK_KP_1 && k <= SDLK_KP_0) || k == SDLK_PERIOD ||
        k == SDLK_KP_PERIOD || k == SDLK_MINUS || k == SDLK_KP_MINUS) {
        if (!file_playing_.empty()) return;
        char ch;
        if (k >= SDLK_0 && k <= SDLK_9) ch = (char)('0' + (k - SDLK_0));
        else if (k == SDLK_KP_0) ch = '0';
        else if (k >= SDLK_KP_1 && k <= SDLK_KP_9) ch = (char)('1' + (k - SDLK_KP_1));
        else ch = '.';
        if (ch == '.' && (number_.empty() || number_.find('.') != std::string::npos)) return;
        if (number_.size() < 7) number_ += ch;
        number_until_ = now_s() + 2.5;
        return;
    }
    switch (k) {
        case SDLK_RETURN:
        case SDLK_KP_ENTER:
            if (!number_.empty()) commit_number();
            else show_osd();
            break;
        case SDLK_BACKSPACE:
            if (!number_.empty()) {
                number_.pop_back();
                number_until_ = now_s() + 2.5;
            } else {
                previous_channel();
            }
            break;
        case SDLK_ESCAPE:
            if (!number_.empty()) number_.clear();
            else if (!file_playing_.empty()) back_to_live();
            else if (c_.is_fullscreen()) c_.set_fullscreen(false);
            else osd_until_ = 0;
            break;
        case SDLK_UP:
        case SDLK_PAGEUP:
            if (cmd) set_volume(c_.settings->volume + 5);
            else if (file_playing_.empty()) channel_step(1);
            break;
        case SDLK_DOWN:
        case SDLK_PAGEDOWN:
            if (cmd) set_volume(c_.settings->volume - 5);
            else if (file_playing_.empty()) channel_step(-1);
            break;
        case SDLK_LEFT: skip(-10); break;
        case SDLK_RIGHT: skip(30); break;
        case SDLK_END:
            if (file_playing_.empty()) {
                c_.player->go_live();
                toast("Live", 1.2);
            }
            break;
        case SDLK_LEFTBRACKET: set_volume(c_.settings->volume - 5); break;
        case SDLK_RIGHTBRACKET: set_volume(c_.settings->volume + 5); break;
        case SDLK_SPACE: {
            PlayerState st = c_.player->state();
            c_.player->set_pause(!st.paused);
            toast(st.paused ? "Play" : "Paused", 1.2);
            break;
        }
        case SDLK_l:
        case SDLK_TAB: open_panel(P_CHANNELS); break;
        case SDLK_g: open_panel(P_GUIDE); break;
        case SDLK_i: show_osd(osd_until_ > now_s() ? 0.01 : 12); break;
        case SDLK_c: toggle_captions(); break;
        case SDLK_a: cycle_audio(); break;
        case SDLK_m: toggle_mute(); break;
        case SDLK_f: c_.set_fullscreen(!c_.is_fullscreen()); break;
        case SDLK_r: toggle_record(); break;
        case SDLK_s: show_signal_ = !show_signal_; break;
        case SDLK_o: open_panel(P_RECORDINGS); break;
        case SDLK_h:
        case SDLK_F1:
        case SDLK_SLASH: open_panel(P_HELP); break;
        case SDLK_p: previous_channel(); break;
        case SDLK_z: {
            static const char* aspects[] = {"no", "16:9", "4:3"};
            int i = 0;
            for (int j = 0; j < 3; j++)
                if (c_.settings->aspect == aspects[j]) i = j;
            c_.settings->aspect = aspects[(i + 1) % 3];
            c_.player->set_aspect(c_.settings->aspect);
            toast(std::string("Aspect: ") + (c_.settings->aspect == "no" ? "auto" : c_.settings->aspect), 1.5);
            break;
        }
        default: break;
    }
}

void Ui::set_ui_size(double v) {
    v = std::max(0.6, std::min(2.0, std::round(v * 20) / 20));
    c_.settings->ui_scale = v;
    edit_.ui_scale = v;
    c_.settings->save();
    toast(sfmt("Interface size %.0f%%%s", v * 100, v == 1.0 ? " (automatic)" : ""), 1.5);
}

void Ui::on_mouse_activity() { mouse_until_ = now_s() + 3.0; }

void Ui::on_mouse_wheel(float dy) {
    if (panel_ != P_NONE) return;
    if (dy != 0) set_volume(c_.settings->volume + (dy > 0 ? 5 : -5));
}

void Ui::on_double_click() {
    if (panel_ == P_NONE) c_.set_fullscreen(!c_.is_fullscreen());
}

// ===========================================================================
// guide navigation
void Ui::guide_move(int drow, int dcol) {
    auto v = c_.channels->visible();
    if (v.empty()) return;
    if (drow) {
        g_row_ = std::max(0, std::min((int)v.size() - 1, g_row_ + drow));
        return;
    }
    const Channel& ch = v[g_row_];
    auto evs = c_.guide->events(ch.key(), g_focus_ - 12 * 3600, g_focus_ + 24 * 3600);
    if (dcol > 0) {
        int64_t nt = 0;
        for (auto& e : evs)
            if (e.start > g_focus_) {
                nt = e.start;
                break;
            }
        for (auto& e : evs)
            if (e.start <= g_focus_ && g_focus_ < e.end()) nt = e.end();
        g_focus_ = nt ? nt : (g_focus_ / 1800 + 1) * 1800;
    } else {
        int64_t nt = 0;
        int64_t cur_start = 0;
        for (auto& e : evs)
            if (e.start <= g_focus_ && g_focus_ < e.end()) cur_start = e.start;
        for (auto& e : evs)
            if (e.end() <= (cur_start ? cur_start : g_focus_) && e.end() > 0) nt = e.start;
        if (nt) g_focus_ = nt;
        else g_focus_ = ((cur_start ? cur_start : g_focus_) - 1) / 1800 * 1800;
        g_focus_ = std::max(g_focus_, now() / 1800 * 1800);
    }
}

void Ui::schedule_event(const Channel& ch, const Event& e) {
    for (auto& r : c_.schedule->all())
        if (r.channel_key == ch.key() && r.start == e.start && r.state == "scheduled") {
            c_.schedule->remove(r.id);
            c_.schedule->save();
            toast("Recording cancelled: " + e.title);
            return;
        }
    Recording r;
    r.channel_key = ch.key();
    r.channel_label = channel_label(ch);
    r.title = e.title;
    r.start = e.start;
    r.end = e.end();
    c_.schedule->add(r);
    c_.schedule->save();
    toast("Will record \"" + e.title + "\" " + format_time(e.start, true));
}

void Ui::guide_activate(bool record) {
    auto v = c_.channels->visible();
    Channel ch;
    Event ev;
    if (g_popup_) {
        ch = g_pop_ch_;
        ev = g_pop_ev_;
    } else {
        if (g_row_ >= (int)v.size()) return;
        ch = v[g_row_];
        auto evs = c_.guide->events(ch.key(), g_focus_, g_focus_ + 1);
        if (evs.empty()) {
            if (!record) {
                tune(ch);
                panel_ = P_NONE;
            }
            return;
        }
        ev = evs[0];
    }
    g_popup_ = false;
    const int64_t t = now();
    if (record) {
        if (ev.start <= t && t < ev.end()) {
            // already on: tune and record now
            RecState rs = c_.engine->recording();
            if (rs.active) {
                toast("Already recording \"" + rs.title + "\" (press R to stop it first)");
                return;
            }
            if (!c_.engine->watching() || c_.engine->current().key() != ch.key()) tune(ch);
            Recording r;
            r.channel_key = ch.key();
            r.channel_label = channel_label(ch);
            r.title = ev.title;
            r.start = t;
            r.end = ev.end();
            c_.schedule->add(r);  // the engine starts it within a tick and says so
            c_.schedule->save();
        } else if (ev.start > t) {
            schedule_event(ch, ev);
        }
        return;
    }
    if (ev.start <= t + 60) {
        tune(ch);
        panel_ = P_NONE;
    } else {
        schedule_event(ch, ev);
    }
}

// ===========================================================================
void Ui::refresh_recordings() {
    rec_files_.clear();
    std::string dir = c_.settings->rec_dir.empty() ? default_rec_dir() : c_.settings->rec_dir;
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        bool ts = n.size() > 3 && n.compare(n.size() - 3, 3, ".ts") == 0;
        bool mp4 = n.size() > 4 && n.compare(n.size() - 4, 4, ".mp4") == 0 &&
                   !(n.size() > 10 && n.compare(n.size() - 10, 10, ".audio.mp4") == 0);  // .audio.mka: not listed
        if (!ts && !mp4) continue;
        RecFile f;
        f.path = dir + "/" + n;
        f.name = n.substr(0, n.rfind('.'));
        struct stat st;
        if (stat(f.path.c_str(), &st) == 0) {
            f.size = (uint64_t)st.st_size;
            f.mtime = (int64_t)st.st_mtime;
        }
        rec_files_.push_back(f);
    }
    closedir(d);
    std::sort(rec_files_.begin(), rec_files_.end(), [](const RecFile& a, const RecFile& b) { return a.mtime > b.mtime; });
    rec_refresh_ = now_s();
}

// ===========================================================================
void Ui::frame() {
    const double t = now_s();
    if (t - last_tick_ > 0.1) {
        last_tick_ = t;
        c_.engine->tick();
        for (auto& m : c_.engine->take_messages()) toast(m, 4.5);
    }
    // hand a new live stream to the player
    std::shared_ptr<LiveStream> v;
    std::vector<ExtAudio> a;
    if (file_playing_.empty() && c_.engine->take_stream(v, a)) {
        c_.player->play_live(v, a);
        live_playing_ = true;
        want_audio_track_ = -1;
    }
    PlayerState st = c_.player->state();
    // captions and preferred audio language once tracks are known
    if (live_playing_ || !file_playing_.empty()) {
        if (captions_on_) {
            bool sel = false;
            int sid = 0;
            for (auto& tr : st.tracks)
                if (tr.type == "sub") {
                    if (!sid) sid = tr.id;
                    sel = sel || tr.selected;
                }
            if (sid && !sel) c_.player->select_sub(sid);
        }
        if (want_audio_track_ < 0) {
            int best = 0, n = 0;
            for (auto& tr : st.tracks)
                if (tr.type == "audio") {
                    n++;
                    if (!best && !c_.settings->audio_lang.empty() && tr.lang == c_.settings->audio_lang) best = tr.id;
                }
            if (n > 0) {
                if (best) c_.player->select_audio(best);
                want_audio_track_ = best ? best : 0;
            }
        }
    }
    // number entry timeout
    if (!number_.empty() && t > number_until_) commit_number();
    // diagnostics histories; inspection ends when something else takes the tuner
    diag_sample();
    if (inspecting_ && !c_.engine->inspecting()) inspecting_ = false;
    // SNR history (signal panel)
    if (t - snr_hist_t_ > 0.5) {
        snr_hist_t_ = t;
        SignalInfo sig = c_.engine->signal();
        snr_hist_.push_back((float)(sig.locked ? sig.snr_db : 0));
        while (snr_hist_.size() > 120) snr_hist_.pop_front();
    }
    // recordings list refresh while open
    if (panel_ == P_RECORDINGS && t - rec_refresh_ > 3) refresh_recordings();

    // window title: what is on
    if (c_.set_title) {
        std::string t = "ATSC TV";
        if (!file_playing_.empty()) t = file_playing_.substr(file_playing_.rfind('/') + 1) + " - ATSC TV";
        else if (c_.engine->watching()) {
            Channel ch = c_.engine->current();
            t = ch.number() + " " + ch.name + " - ATSC TV";
        }
        c_.set_title(t);
    }
    draw_video_state();
    if (c_.channels->size() == 0 && !c_.engine->scan_state().active && panel_ == P_NONE && file_playing_.empty() &&
        !inspecting_)
        draw_welcome();
    if (!file_playing_.empty()) draw_playback_bar();
    else if (panel_ == P_NONE && (t < osd_until_ || (st.paused && live_playing_))) draw_osd();
    draw_number_entry();
    if (show_signal_) draw_signal();
    if (diag_open_) {
        diag_refresh();
        draw_diag();
    } else {
        diag_hovered_ = false;
    }
    if (inspecting_ && panel_ == P_NONE && !diag_open_) draw_inspect_banner();
    // panels over the diagnostics window: less see-through, so the two do not mix
    if (diag_open_) ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.055f, 0.065f, 0.085f, 0.985f));
    switch (panel_) {
        case P_CHANNELS: draw_channels(); break;
        case P_GUIDE: draw_guide(); break;
        case P_SETTINGS: draw_settings(); break;
        case P_SCAN: draw_scan(); break;
        case P_RECORDINGS: draw_recordings(); break;
        case P_HELP: draw_help(); break;
        default: break;
    }
    if (g_popup_) draw_event_popup();
    if (diag_open_) ImGui::PopStyleColor();
    if (t < mouse_until_ && panel_ == P_NONE && (c_.channels->size() > 0 || inspecting_) && !diag_hovered_)
        draw_toolbar();
    draw_toasts();
}

// ===========================================================================
// drawing
void Ui::draw_video_state() {
    ImGuiIO& io = ImGui::GetIO();
    const float s = scale_;
    PlayerState st = c_.player->state();
    std::string msg, sub;
    const bool scanning = c_.engine->scan_state().active;
    if (!file_playing_.empty()) {
        if (!st.last_error.empty()) msg = "Cannot play this recording (" + st.last_error + ")";
    } else if (c_.engine->watching() && !scanning) {
        std::string why = c_.engine->waiting_reason();
        Channel ch = c_.engine->current();
        if (!why.empty()) msg = why;
        else if (!st.has_video && live_playing_) msg = "Waiting for video";
        else if (!live_playing_) msg = "Starting";
        if (!msg.empty()) {
            sub = channel_label(ch);
            if (ch.encrypted) sub += "  (encrypted)";
            else if (ch.limit == "broadband") sub += "  (internet service)";
        }
        if (st.has_video && !st.last_error.empty() && msg.empty()) msg = st.last_error;
        // ATSC 3.0 audio in AC-4 only: say why there is no sound (for a while after tuning)
        if (ch.standard == 3 && st.has_video && live_playing_ && st.audio_codec.empty() &&
            c_.engine->a3_audio_undecodable() && now_s() - tuned_at_ > 3 && now_s() - tuned_at_ < 20)
            sub = ac4_supported()
                      ? "No sound: this channel's AC-4 audio could not be decoded (immersive object audio is not supported)"
                      : "No sound: this channel's audio is AC-4, and this build has no AC-4 decoder";
    }
    if (msg.empty() && sub.empty()) return;
    // a note over a playing picture goes near the top (lower down while the
    // diagnostics window may be there), a status message in the middle
    const float note_y = diag_open_ ? io.DisplaySize.y * 0.72f : 90 * s;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, msg.empty() ? note_y : io.DisplaySize.y * 0.42f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(msg.empty() ? 0.6f : 0.75f);
    ImGui::Begin("##state", nullptr, kOverlay | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs);
    if (!msg.empty()) {
        ImGui::PushFont(f_large_);
        // animated dots while waiting
        std::string dots;
        if (msg.find("No ") != 0 && msg.find("encrypted") == std::string::npos && msg.find("Cannot") != 0)
            dots = std::string((int)(now_s() * 2) % 4, '.');
        ImGui::TextUnformatted((msg + dots).c_str());
        ImGui::PopFont();
    }
    if (!sub.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, kDim);
        ImGui::TextUnformatted(sub.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::Dummy(ImVec2(360 * s, 1));
    ImGui::End();
}

void Ui::draw_welcome() {
    const float s = scale_;
    panel_begin("##welcome", 640 * s, 0, s);
    ImGui::PushFont(f_large_);
    ImGui::TextUnformatted("ATSC TV");
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    ImGui::TextWrapped("Over-the-air ATSC 1.0 and ATSC 3.0 television with an Airspy Mini.");
    ImGui::PopStyleColor();
    ImGui::Separator();
    if (!c_.tuner_error.empty() && !c_.engine->tuner_running()) {
        ImGui::PushStyleColor(ImGuiCol_Text, kBad);
        ImGui::TextWrapped("%s", c_.tuner_error.c_str());
        ImGui::PopStyleColor();
        if (ImGui::Button("Retry")) {
            std::string err;
            if (c_.engine->restart(&err)) c_.tuner_error.clear();
            else c_.tuner_error = err;
        }
        ImGui::SameLine();
    } else {
        ImGui::TextWrapped(
            "No channels yet. Connect your antenna, then scan the TV band. The scan takes about two minutes and "
            "collects the channel names and program guide from each station.");
        ImGui::Spacing();
        if (ImGui::Button("Scan for channels", ImVec2(240 * s, 0))) open_panel(P_SCAN);
        ImGui::SameLine();
    }
    if (ImGui::Button("Settings")) open_panel(P_SETTINGS);
    ImGui::SameLine();
    if (ImGui::Button("Keyboard shortcuts")) open_panel(P_HELP);
    if (c_.virtual_tuner) {
        ImGui::PushStyleColor(ImGuiCol_Text, kWarn);
        ImGui::TextWrapped("Virtual tuner: %s", c_.settings->virtual_dir.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::End();
}

void Ui::draw_osd() {
    ImGuiIO& io = ImGui::GetIO();
    const float s = scale_;
    if (!c_.engine->watching()) return;
    Channel ch = c_.engine->current();
    PlayerState st = c_.player->state();
    // when paused or rewound, describe what is on screen, not what is on air
    const double behind = st.behind();
    const bool shifted = behind > 3.0;
    const int64_t t_view = now() - (int64_t)behind;
    Event cur, nxt;
    bool have = c_.guide->now_next(ch.key(), t_view, &cur, &nxt);
    SignalInfo sig = c_.engine->signal();
    RecState rec = c_.engine->recording();
    const float W = std::min(io.DisplaySize.x * 0.92f, 1400 * s);
    const float H = 168 * s;
    ImGui::SetNextWindowPos(ImVec2((io.DisplaySize.x - W) * 0.5f, io.DisplaySize.y - H - 28 * s));
    ImGui::SetNextWindowSize(ImVec2(W, H));
    ImGui::Begin("##osd", nullptr, kOverlay | ImGuiWindowFlags_NoInputs);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 o = ImGui::GetWindowPos();
    // left: number + name
    ImGui::PushFont(f_huge_);
    ImGui::PushStyleColor(ImGuiCol_Text, kAccent);
    ImGui::TextUnformatted(ch.number().c_str());
    ImGui::PopStyleColor();
    const float num_w = ImGui::GetItemRectSize().x;
    ImGui::PopFont();
    ImGui::SameLine(0, 18 * s);
    ImGui::BeginGroup();
    ImGui::PushFont(f_medium_);
    ImGui::TextUnformatted(ch.name.empty() ? "Unknown" : ch.name.c_str());
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    char rfl[64];
    snprintf(rfl, sizeof rfl, "RF %d  ·  ATSC %s", ch.rf, ch.standard == 3 ? "3.0" : "1.0");
    ImGui::TextUnformatted(rfl);
    ImGui::PopStyleColor();
    ImGui::EndGroup();
    // right: clock + signal
    {
        std::string clock = format_time(now());
        ImGui::PushFont(f_medium_);
        ImVec2 cs = ImGui::CalcTextSize(clock.c_str());
        dl->AddText(f_medium_, fpx(f_medium_), ImVec2(o.x + W - cs.x - 18 * s, o.y + 14 * s), kText,
                    clock.c_str());
        ImGui::PopFont();
        // signal bars
        double snr = sig.locked ? sig.snr_db : 0;
        int bars = sig.standard == 1 ? (int)std::floor((snr - 14) / 3.5) : (int)std::floor((snr - 3) / 5);
        bars = std::max(sig.locked ? 1 : 0, std::min(5, bars));
        const float bx = o.x + W - 18 * s - 5 * 9 * s, by = o.y + 58 * s;
        for (int i = 0; i < 5; i++) {
            float h = (6 + 4 * i) * s;
            ImU32 c = i < bars ? (bars >= 3 ? kGood : bars == 2 ? kWarn : kBad) : IM_COL32(80, 86, 98, 255);
            dl->AddRectFilled(ImVec2(bx + i * 9 * s, by + 22 * s - h), ImVec2(bx + i * 9 * s + 6 * s, by + 22 * s), c,
                              1.5f * s);
        }
        if (sig.locked) {
            char b[32];
            snprintf(b, sizeof b, "%.1f dB", sig.snr_db);
            ImVec2 ts = ImGui::CalcTextSize(b);
            dl->AddText(ImVec2(bx - ts.x - 10 * s, by + 4 * s), kDim, b);
        }
    }
    // program info
    ImGui::SetCursorPosY(86 * s);
    ImGui::SetCursorPosX(16 * s);
    if (have && !cur.title.empty()) {
        ImGui::PushFont(f_medium_);
        ImGui::TextUnformatted(trunc_fit(cur.title, W * 0.5f).c_str());
        ImGui::PopFont();
        ImGui::SameLine(0, 14 * s);
        ImGui::PushStyleColor(ImGuiCol_Text, kDim);
        std::string tr = format_time(cur.start) + " – " + format_time(cur.end());
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 4 * s);
        ImGui::TextUnformatted(tr.c_str());
        ImGui::PopStyleColor();
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, kDim);
        ImGui::PushFont(f_medium_);
        ImGui::TextUnformatted("No program information");
        ImGui::PopFont();
        ImGui::PopStyleColor();
    }
    // badges
    ImGui::SameLine(0, 18 * s);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 4 * s);
    if (have && !cur.rating.empty()) {
        badge(cur.rating.c_str(), kDim);
        ImGui::SameLine();
    }
    bool has_cc = (have && cur.cc);
    for (auto& tr : st.tracks)
        if (tr.type == "sub") has_cc = true;
    if (has_cc) {
        badge("CC", captions_on_ ? kAccent : kDim);
        ImGui::SameLine();
    }
    if (st.vh > 0) {
        char b[32];
        snprintf(b, sizeof b, "%d%s", st.vh, st.interlaced ? "i" : "p");
        badge(b, kDim);
        ImGui::SameLine();
    }
    if (!st.audio_codec.empty()) {
        std::string ac = st.audio_codec;
        for (auto& c : ac) c = (char)toupper((unsigned char)c);
        if (ac == "AC3") ac = "AC-3";
        if (ac == "EAC3") ac = "E-AC-3";
        if (ac == "AC4") ac = "AC-4";
        if (!st.audio_channels.empty()) ac += " " + st.audio_channels;
        badge(ac.c_str(), kDim);
        ImGui::SameLine();
    }
    if (ch.encrypted) {
        badge("ENCRYPTED", kWarn);
        ImGui::SameLine();
    } else if (ch.limit == "broadband") {
        badge("INTERNET", kWarn);
        ImGui::SameLine();
    }
    if (rec.active) {
        ImVec2 p = ImGui::GetCursorScreenPos();
        float r = 6 * s;
        if (fmod(now_s(), 1.0) < 0.7) dl->AddCircleFilled(ImVec2(p.x + r, p.y + ImGui::GetFontSize() * 0.5f), r, kRec);
        ImGui::Dummy(ImVec2(2 * r + 4 * s, 1));
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, kRec);
        ImGui::TextUnformatted("REC");
        ImGui::PopStyleColor();
    }
    if (st.paused) {
        ImGui::SameLine();
        badge("PAUSED", kWarn);
    }
    if (st.live && st.vh > 0) {
        ImGui::SameLine();
        if (shifted) {
            std::string b = "-" + format_duration((int)behind);
            badge(b.c_str(), kWarn);
        } else {
            badge("LIVE", kRec);
        }
    }
    ImGui::NewLine();
    // progress + next
    if (have && cur.duration > 0) {
        auto at = [&](double t) { return (float)std::max(0.0, std::min(1.0, (t - cur.start) / cur.duration)); };
        const double tn = (double)now();
        ImVec2 p0(o.x + 16 * s, o.y + H - 34 * s);
        float pw = W * 0.55f;
        dl->AddRectFilled(p0, ImVec2(p0.x + pw, p0.y + 5 * s), IM_COL32(70, 76, 90, 255), 3 * s);
        if (shifted) {
            // what the pause buffer holds, then where playback is
            const double b0 = tn - (st.cache_end - st.buf_start);
            dl->AddRectFilled(ImVec2(p0.x + pw * at(b0), p0.y), ImVec2(p0.x + pw * at(tn), p0.y + 5 * s), kAccentDim,
                              3 * s);
            const float fx = p0.x + pw * at((double)t_view);
            dl->AddRectFilled(p0, ImVec2(fx, p0.y + 5 * s), kAccent, 3 * s);
            dl->AddRectFilled(ImVec2(fx - 1.5f * s, p0.y - 4 * s), ImVec2(fx + 1.5f * s, p0.y + 9 * s), kText);
        } else {
            dl->AddRectFilled(p0, ImVec2(p0.x + pw * at(tn), p0.y + 5 * s), kAccent, 3 * s);
        }
        if (nxt.duration > 0) {
            std::string nt = "Next: " + nxt.title + "  " + format_time(nxt.start);
            dl->AddText(ImVec2(p0.x + pw + 18 * s, p0.y - 8 * s), kDim, trunc_fit(nt, W - pw - 60 * s).c_str());
        }
    }
    (void)num_w;
    ImGui::End();
}

void Ui::draw_number_entry() {
    if (number_.empty()) return;
    const float s = scale_;
    ImGui::SetNextWindowPos(ImVec2(28 * s, 28 * s));
    ImGui::SetNextWindowBgAlpha(0.82f);
    ImGui::Begin("##num", nullptr, kOverlay | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs);
    ImGui::PushFont(f_huge_);
    ImGui::PushStyleColor(ImGuiCol_Text, kAccent);
    ImGui::Text("%s%s", number_.c_str(), fmod(now_s(), 1.0) < 0.5 ? "_" : " ");
    ImGui::PopStyleColor();
    ImGui::PopFont();
    int major = atoi(number_.c_str()), minor = -1;
    size_t dot = number_.find('.');
    if (dot != std::string::npos && dot + 1 < number_.size()) minor = atoi(number_.c_str() + dot + 1);
    Channel ch;
    if (c_.channels->find_number(major, minor, ch)) {
        ImGui::PushStyleColor(ImGuiCol_Text, kDim);
        ImGui::TextUnformatted(channel_label(ch).c_str());
        ImGui::PopStyleColor();
    }
    ImGui::End();
}

void Ui::draw_channels() {
    ImGuiIO& io = ImGui::GetIO();
    const float s = scale_;
    auto v = c_.channels->visible();
    const float W = std::min(520 * s, io.DisplaySize.x * 0.45f);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - W - 20 * s, 20 * s));
    ImGui::SetNextWindowSize(ImVec2(W, io.DisplaySize.y - 40 * s));
    ImGui::Begin("##channels", nullptr, kOverlay);
    ImGui::PushFont(f_medium_);
    ImGui::Text("Channels");
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    ImGui::Text("%zu", v.size());
    ImGui::PopStyleColor();
    ImGui::Separator();
    ImGui::BeginChild("##chlist", ImVec2(0, -ImGui::GetTextLineHeightWithSpacing() * 1.6f), ImGuiChildFlags_None);
    const std::string cur = c_.engine->watching() ? c_.engine->current().key() : "";
    for (int i = 0; i < (int)v.size(); i++) {
        const Channel& ch = v[i];
        ImGui::PushID(i);
        const float rowh = 54 * s;
        ImVec2 p = ImGui::GetCursorScreenPos();
        bool sel = i == list_sel_;
        if (ImGui::Selectable("##row", sel, ImGuiSelectableFlags_AllowDoubleClick, ImVec2(0, rowh))) {
            list_sel_ = i;
            tune(ch);
        }
        if (sel && list_scroll_) {
            ImGui::SetScrollHereY(0.4f);
            list_scroll_ = false;
        }
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (ch.key() == cur) dl->AddRectFilled(p, ImVec2(p.x + 4 * s, p.y + rowh), kAccent);
        dl->AddText(f_medium_, fpx(f_medium_), ImVec2(p.x + 14 * s, p.y + 5 * s), kAccent, ch.number().c_str());
        float x2 = p.x + 110 * s;
        std::string name = ch.name + (ch.favorite ? "  *" : "");
        dl->AddText(f_medium_, fpx(f_medium_), ImVec2(x2, p.y + 5 * s), kText, name.c_str());
        Event e;
        std::string sub;
        if (now_next(ch, &e, nullptr) && !e.title.empty()) sub = e.title;
        if (ch.standard == 3) sub = "ATSC 3.0" + std::string(sub.empty() ? "" : "  ·  ") + sub;
        if (ch.encrypted) sub = "Encrypted  ·  " + sub;
        else if (ch.limit == "broadband") sub = "Internet service  ·  " + sub;
        if (!sub.empty()) {
            ImGui::PushFont(f_small_);
            dl->AddText(f_small_, fpx(f_small_), ImVec2(x2, p.y + 32 * s), kDim,
                        trunc_fit(sub, W - 150 * s).c_str());
            ImGui::PopFont();
        }
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    ImGui::TextUnformatted("Enter: watch    *: favorite    G: guide    Esc: close");
    ImGui::PopStyleColor();
    ImGui::End();
}

void Ui::draw_guide() {
    ImGuiIO& io = ImGui::GetIO();
    const float s = scale_;
    auto v = c_.channels->visible();
    const float M = 20 * s;
    ImGui::SetNextWindowPos(ImVec2(M, M));
    ImGui::SetNextWindowSize(ImVec2(io.DisplaySize.x - 2 * M, io.DisplaySize.y - 2 * M));
    ImGui::Begin("##guide", nullptr, kOverlay | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
    const int64_t tnow = now();
    // header
    ImGui::PushFont(f_medium_);
    ImGui::Text("Guide");
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    char dbuf[64];
    {
        time_t tt = (time_t)g_focus_;
        struct tm lt;
        localtime_r(&tt, &lt);
        strftime(dbuf, sizeof dbuf, "%A, %B %e", &lt);
    }
    ImGui::Text("%s   ·   now %s", dbuf, format_time(tnow).c_str());
    ImGui::PopStyleColor();
    // geometry
    const float left = wp.x + 16 * s, top = wp.y + 64 * s;
    const float label_w = 230 * s;
    const float grid_x = left + label_w, grid_w = ws.x - 32 * s - label_w;
    const float detail_h = 150 * s;
    const float row_h = 46 * s, head_h = 30 * s;
    const int slots = std::max(3, std::min(8, (int)(grid_w / (170 * s))));
    const int64_t span = (int64_t)slots * 1800;
    // keep the focus visible
    if (g_focus_ < g_t0_) g_t0_ = g_focus_ / 1800 * 1800;
    if (g_focus_ >= g_t0_ + span) g_t0_ = g_focus_ / 1800 * 1800 - span + 1800;
    g_t0_ = std::max(g_t0_, tnow / 1800 * 1800);
    const float px_per_s = grid_w / (float)span;
    const int rows = std::max(1, (int)((ws.y - 64 * s - head_h - detail_h - 20 * s) / row_h));
    if (g_row_ < g_row0_) g_row0_ = g_row_;
    if (g_row_ >= g_row0_ + rows) g_row0_ = g_row_ - rows + 1;
    g_row0_ = std::max(0, std::min(g_row0_, (int)v.size() - rows));  // no empty rows below the last channel
    // time header
    for (int i = 0; i < slots; i++) {
        float x = grid_x + i * 1800 * px_per_s;
        dl->AddText(ImVec2(x + 6 * s, top + 4 * s), kDim, format_time(g_t0_ + i * 1800).c_str());
        dl->AddLine(ImVec2(x, top), ImVec2(x, top + head_h), IM_COL32(70, 76, 90, 255));
    }
    // rows
    Event sel_ev;
    bool have_sel = false;
    Channel sel_ch;
    const float gy = top + head_h + 4 * s;
    for (int r = 0; r < rows && g_row0_ + r < (int)v.size(); r++) {
        const int ci = g_row0_ + r;
        const Channel& ch = v[ci];
        const float y = gy + r * row_h;
        const bool row_sel = ci == g_row_;
        dl->AddRectFilled(ImVec2(left, y), ImVec2(left + label_w - 6 * s, y + row_h - 4 * s),
                          row_sel ? IM_COL32(44, 56, 80, 255) : kCell, 6 * s);
        dl->AddText(f_medium_, fpx(f_medium_), ImVec2(left + 10 * s, y + 9 * s), kAccent, ch.number().c_str());
        ImGui::PushFont(f_body_);
        dl->AddText(ImVec2(left + 92 * s, y + 12 * s), kText, trunc_fit(ch.name, label_w - 104 * s).c_str());
        ImGui::PopFont();
        auto evs = c_.guide->events(ch.key(), g_t0_, g_t0_ + span);
        // background for empty space
        dl->AddRectFilled(ImVec2(grid_x, y), ImVec2(grid_x + grid_w, y + row_h - 4 * s), IM_COL32(24, 28, 36, 200),
                          6 * s);
        if (evs.empty()) {
            bool sel_here = row_sel;
            ImU32 bg = sel_here ? kCellSel : kCell;
            dl->AddRectFilled(ImVec2(grid_x + 2 * s, y), ImVec2(grid_x + grid_w, y + row_h - 4 * s), bg, 6 * s);
            dl->AddText(ImVec2(grid_x + 12 * s, y + 12 * s), kDim, "No program information");
        }
        for (auto& e : evs) {
            float x0 = grid_x + std::max(0.0f, (float)(e.start - g_t0_) * px_per_s);
            float x1 = grid_x + std::min(grid_w, (float)(e.end() - g_t0_) * px_per_s);
            if (x1 - x0 < 3 * s) continue;
            const bool on_now = e.start <= tnow && tnow < e.end();
            const bool sel = row_sel && e.start <= g_focus_ && g_focus_ < e.end();
            bool scheduled = false;
            for (auto& rr : c_.schedule->all())
                if (rr.channel_key == ch.key() && rr.start <= e.start + 60 && rr.end >= e.end() - 60 &&
                    (rr.state == "scheduled" || rr.state == "recording"))
                    scheduled = true;
            dl->AddRectFilled(ImVec2(x0 + 2 * s, y), ImVec2(x1 - 2 * s, y + row_h - 4 * s),
                              sel ? kCellSel : on_now ? kCellNow : kCell, 6 * s);
            ImVec4 clip(x0 + 8 * s, y, x1 - 8 * s, y + row_h);
            float tx = x0 + 10 * s;
            if (scheduled) {
                dl->AddCircleFilled(ImVec2(tx + 5 * s, y + row_h * 0.5f - 2 * s), 5 * s, kRec);
                tx += 16 * s;
            }
            dl->AddText(f_body_, fpx(f_body_), ImVec2(tx, y + 6 * s), kText, e.title.c_str(), nullptr, 0, &clip);
            std::string tl = format_time(e.start);
            dl->AddText(f_small_, fpx(f_small_), ImVec2(tx, y + 26 * s), kDim, tl.c_str(), nullptr, 0, &clip);
            if (sel) {
                sel_ev = e;
                have_sel = true;
                sel_ch = ch;
            }
            // mouse
            if (ImGui::IsMouseHoveringRect(ImVec2(x0, y), ImVec2(x1, y + row_h)) && ImGui::IsMouseClicked(0)) {
                g_row_ = ci;
                g_focus_ = std::max(e.start, tnow);
                if (ImGui::IsMouseDoubleClicked(0)) {
                    g_pop_ch_ = ch;
                    g_pop_ev_ = e;
                    g_popup_ = true;
                }
            }
        }
        if (ImGui::IsMouseHoveringRect(ImVec2(left, y), ImVec2(left + label_w, y + row_h)) &&
            ImGui::IsMouseDoubleClicked(0)) {
            tune(ch);
            panel_ = P_NONE;
        }
    }
    // now line
    if (tnow >= g_t0_ && tnow < g_t0_ + span) {
        float x = grid_x + (tnow - g_t0_) * px_per_s;
        dl->AddLine(ImVec2(x, top + head_h - 6 * s), ImVec2(x, gy + rows * row_h), IM_COL32(255, 90, 90, 200),
                    2 * s);
    }
    // details of the selection
    const float dy = wp.y + ws.y - detail_h - 12 * s;
    dl->AddRectFilled(ImVec2(left, dy), ImVec2(wp.x + ws.x - 16 * s, wp.y + ws.y - 12 * s), IM_COL32(24, 28, 36, 230),
                      8 * s);
    // the description scrolls inside the box when it is long
    const float hint_h = ImGui::GetTextLineHeight() + 10 * s;
    ImGui::SetCursorScreenPos(ImVec2(left + 14 * s, dy + 10 * s));
    ImGui::BeginChild("##gdetail", ImVec2(wp.x + ws.x - 30 * s - (left + 14 * s), detail_h - 20 * s - hint_h),
                      ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    if (have_sel) {
        ImGui::PushFont(f_medium_);
        ImGui::TextUnformatted(sel_ev.title.c_str());
        ImGui::PopFont();
        ImGui::PushStyleColor(ImGuiCol_Text, kDim);
        std::string when = sel_ch.number() + " " + sel_ch.name + "   ·   " + format_time(sel_ev.start, true) + " – " +
                           format_time(sel_ev.end()) + "   ·   " + std::to_string(sel_ev.duration / 60) + " min";
        if (!sel_ev.rating.empty()) when += "   ·   " + sel_ev.rating;
        if (!sel_ev.genre.empty()) when += "   ·   " + sel_ev.genre;
        if (sel_ev.cc) when += "   ·   CC";
        ImGui::TextUnformatted(when.c_str());
        ImGui::PopStyleColor();
        if (!sel_ev.desc.empty()) ImGui::TextWrapped("%s", sel_ev.desc.c_str());
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, kDim);
        ImGui::TextWrapped("Guide data comes from each station's PSIP. Stations you have not tuned recently may "
                           "show no information; tune them or rescan to refresh.");
        ImGui::PopStyleColor();
    }
    ImGui::EndChild();
    ImGui::SetCursorScreenPos(ImVec2(left + 14 * s, wp.y + ws.y - 12 * s - ImGui::GetTextLineHeight() - 10 * s));
    ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    ImGui::TextUnformatted("Arrows: move    Enter: details / watch    R: record    L: channels    Esc: close");
    ImGui::PopStyleColor();
    ImGui::End();
}

void Ui::draw_event_popup() {
    const float s = scale_;
    ImGui::SetNextWindowFocus();
    ImGui::SetNextWindowBgAlpha(1.0f);
    panel_begin("##evpop", 740 * s, 0, s);
    const Event& e = g_pop_ev_;
    ImGui::PushFont(f_large_);
    ImGui::TextWrapped("%s", e.title.c_str());
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    std::string when = g_pop_ch_.number() + " " + g_pop_ch_.name + "   ·   " + format_time(e.start, true) + " – " +
                       format_time(e.end());
    ImGui::TextWrapped("%s", when.c_str());
    if (!e.rating.empty() || e.cc) ImGui::Text("%s%s", e.rating.c_str(), e.cc ? "   CC" : "");
    ImGui::PopStyleColor();
    if (!e.desc.empty()) {
        ImGui::Spacing();
        ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, panel_room(footer_height(), s)));
        ImGui::BeginChild("##evdesc", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY);
        ImGui::TextWrapped("%s", e.desc.c_str());
        ImGui::EndChild();
    }
    ImGui::Spacing();
    const int64_t t = now();
    const bool on = e.start <= t && t < e.end();
    if (on || e.start <= t + 60) {
        if (ImGui::Button("Watch", ImVec2(140 * s, 0))) guide_activate(false);
        ImGui::SameLine();
    }
    bool scheduled = false;
    for (auto& r : c_.schedule->all())
        if (r.channel_key == g_pop_ch_.key() && r.start == e.start && r.state == "scheduled") scheduled = true;
    if (ImGui::Button(scheduled ? "Cancel recording" : on ? "Record now" : "Record", ImVec2(180 * s, 0)))
        guide_activate(true);
    ImGui::SameLine();
    if (ImGui::Button("Close", ImVec2(120 * s, 0))) g_popup_ = false;
    ImGui::End();
}

void Ui::draw_signal() {
    const float s = scale_;
    SignalInfo sig = c_.engine->signal();
    ImGui::SetNextWindowPos(ImVec2(20 * s, 20 * s));
    ImGui::SetNextWindowSize(ImVec2(440 * s, 0));
    ImGui::SetNextWindowBgAlpha(0.85f);
    ImGui::Begin("##signal", nullptr, kOverlay | ImGuiWindowFlags_NoInputs);
    ImGui::PushFont(f_medium_);
    ImGui::Text("Signal");
    ImGui::PopFont();
    const char* stdn = sig.standard == 1 ? "ATSC 1.0 (8-VSB)" : sig.standard == 3 ? "ATSC 3.0 (OFDM)"
                       : sig.standard == -1 ? "no signal" : "detecting";
    ImGui::Text("RF %d  (%.0f MHz)  %s", sig.rf, sig.freq_hz / 1e6, stdn);
    ImU32 lc = sig.locked ? kGood : kBad;
    ImGui::PushStyleColor(ImGuiCol_Text, lc);
    ImGui::Text("%s", sig.locked ? "Locked" : "Not locked");
    ImGui::PopStyleColor();
    if (sig.standard == 1 || sig.standard == 3) {
        float q = (float)std::max(0.0, std::min(1.0, (sig.snr_db - (sig.standard == 1 ? 12 : 0)) / 22.0));
        char b[48];
        snprintf(b, sizeof b, "SNR %.1f dB", sig.snr_db);
        ImGui::ProgressBar(q, ImVec2(-1, 0), b);
        std::vector<float> h(snr_hist_.begin(), snr_hist_.end());
        if (!h.empty())
            ImGui::PlotLines("##snr", h.data(), (int)h.size(), 0, nullptr, 0.0f, 35.0f, ImVec2(-1, 60 * s));
        ImGui::Text("Carrier offset %+.0f Hz   Clock %+.1f ppm", sig.cfo_hz, sig.ppm);
        ImGui::Text("%s %llu   errors %llu", sig.standard == 1 ? "Packets" : "FEC blocks",
                    (unsigned long long)sig.packets, (unsigned long long)sig.errors);
    }
    const bool have_iq = sig.level_dbfs > -119.0;  // TS / pcap sources have no RF level
    if (have_iq) ImGui::Text("Input level %.1f dBFS", sig.level_dbfs);
    ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 400 * s);
    if (!sig.detail.empty()) ImGui::TextWrapped("%s", sig.detail.c_str());
    ImGui::TextWrapped("%s", sig.source.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    if (have_iq && sig.level_dbfs > -6) {
        ImGui::PushStyleColor(ImGuiCol_Text, kWarn);
        ImGui::TextWrapped("Input is near clipping: lower the gain.");
        ImGui::PopStyleColor();
    } else if (have_iq && sig.level_dbfs < -45 && !sig.virtual_src) {
        ImGui::PushStyleColor(ImGuiCol_Text, kWarn);
        ImGui::TextWrapped("Input level is low: raise the gain.");
        ImGui::PopStyleColor();
    }
    PlayerState st = c_.player->state();
    if (st.vw) {
        ImGui::Separator();
        ImGui::Text("Video %s %dx%d%s %.2f fps", st.video_codec.c_str(), st.vw, st.vh, st.interlaced ? "i" : "p",
                    st.fps);
        ImGui::Text("Audio %s %s   buffer %.1f s", st.audio_codec.c_str(), st.audio_channels.c_str(), st.cache_secs);
    }
    ImGui::End();
}

void Ui::draw_settings() {
    const float s = scale_;
    panel_begin("##settings", 800 * s, 660 * s, s);
    ImGui::PushFont(f_medium_);
    ImGui::Text("Settings");
    ImGui::PopFont();
    // each tab scrolls on its own; Save and Close stay at the bottom
    const float foot = footer_height() + ImGui::GetStyle().ItemSpacing.y;
    Settings& e = edit_;
    bool tuner_restart = false, gains = false;
    if (ImGui::BeginTabBar("##tabs")) {
        if (ImGui::BeginTabItem("Tuner", nullptr, set_tab_force_ == 0 ? ImGuiTabItemFlags_SetSelected : 0)) {
            ImGui::BeginChild("##stab", ImVec2(0, -foot));
            int sr = e.sample_rate >= 9e6 ? 0 : 1;
            const char* srs[] = {"10 MS/s (recommended; unofficial Mini rate)", "6 MS/s (official; band edges cut)"};
            if (ImGui::Combo("Sample rate", &sr, srs, 2)) {
                e.sample_rate = sr == 0 ? 10e6 : 6e6;
                tuner_restart = true;
            }
            const char* modes[] = {"Linearity preset", "Sensitivity preset", "Manual"};
            if (ImGui::Combo("Gain mode", &e.gain_mode, modes, 3)) gains = true;
            if (e.gain_mode < 2) {
                if (ImGui::SliderInt("Gain", &e.gain, 0, 21)) gains = true;
            } else {
                gains |= ImGui::SliderInt("LNA", &e.lna, 0, 14);
                gains |= ImGui::SliderInt("Mixer", &e.mixer, 0, 15);
                gains |= ImGui::SliderInt("VGA", &e.vga, 0, 15);
            }
            if (ImGui::Checkbox("Bias tee (4.5 V for a mast amplifier)", &e.bias_tee)) gains = true;
            char ser[64];
            snprintf(ser, sizeof ser, "%s", e.serial.c_str());
            if (ImGui::InputText("Device serial (hex, empty = first)", ser, sizeof ser)) {
                e.serial = ser;
                edit_dirty_ = true;
            }
            char vd[512];
            snprintf(vd, sizeof vd, "%s", e.virtual_dir.c_str());
            if (ImGui::InputText("Virtual tuner folder (testing)", vd, sizeof vd)) {
                e.virtual_dir = vd;
                edit_dirty_ = true;
            }
            ImGui::PushStyleColor(ImGuiCol_Text, kDim);
            ImGui::TextWrapped("Watch the input level in the signal meter (S) or the RF tab of the diagnostics window "
                               "(D). Raise the gain for distant stations; lower it if strong local stations overload "
                               "the tuner.");
            ImGui::PopStyleColor();
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Picture & sound", nullptr, set_tab_force_ == 1 ? ImGuiTabItemFlags_SetSelected : 0)) {
            ImGui::BeginChild("##stab", ImVec2(0, -foot));
            const char* hw[] = {"auto-safe", "no"};
            const char* hw_l[] = {"On (when the codec supports it)", "Off"};
            int h = e.hwdec == "no" ? 1 : 0;
            if (ImGui::Combo("Hardware decoding", &h, hw_l, 2)) {
                e.hwdec = hw[h];
                c_.player->set_option("hwdec", e.hwdec);
                edit_dirty_ = true;
            }
            const char* di[] = {"auto", "yes", "no"};
            const char* di_l[] = {"Automatic (1080i)", "Always", "Never"};
            int d = e.deinterlace == "yes" ? 1 : e.deinterlace == "no" ? 2 : 0;
            if (ImGui::Combo("Deinterlace", &d, di_l, 3)) {
                e.deinterlace = di[d];
                c_.player->set_option("deinterlace", e.deinterlace);
                edit_dirty_ = true;
            }
            const char* asp[] = {"no", "16:9", "4:3"};
            const char* asp_l[] = {"As broadcast", "16:9", "4:3"};
            int a = e.aspect == "16:9" ? 1 : e.aspect == "4:3" ? 2 : 0;
            if (ImGui::Combo("Aspect ratio", &a, asp_l, 3)) {
                e.aspect = asp[a];
                c_.player->set_aspect(e.aspect);
                edit_dirty_ = true;
            }
            const char* langs[] = {"eng", "spa", "fre", "kor", "vie", "chi"};
            const char* lang_l[] = {"English", "Spanish", "French", "Korean", "Vietnamese", "Chinese"};
            int l = 0;
            for (int i = 0; i < 6; i++)
                if (e.audio_lang == langs[i]) l = i;
            if (ImGui::Combo("Preferred audio language", &l, lang_l, 6)) {
                e.audio_lang = langs[l];
                edit_dirty_ = true;
            }
            float vol = (float)e.volume;
            if (ImGui::SliderFloat("Volume", &vol, 0, 130, "%.0f%%")) {
                e.volume = vol;
                c_.player->set_volume(vol);
                edit_dirty_ = true;
            }
            if (ImGui::Checkbox("Captions on by default", &e.captions)) edit_dirty_ = true;
            {
                static const int mins[] = {0, 5, 10, 20, 30, 60};
                static const char* labels[] = {"Off (about half a minute, in memory)", "5 minutes", "10 minutes",
                                               "20 minutes", "30 minutes", "60 minutes"};
                int ti = 0;
                for (int i = 0; i < 6; i++)
                    if (e.timeshift_minutes >= mins[i]) ti = i;
                if (ImGui::Combo("Pause / rewind live TV", &ti, labels, 6)) {
                    e.timeshift_minutes = mins[ti];
                    c_.player->set_live_buffer(e.timeshift_minutes, cache_dir());
                    edit_dirty_ = true;
                }
                if (e.timeshift_minutes > 0) {
                    ImGui::PushStyleColor(ImGuiCol_Text, kDim);
                    ImGui::TextWrapped("Uses up to about %.1f GB of temporary disk space in %s while watching "
                                       "(freed when you change channels or quit). Applies from the next channel "
                                       "change.",
                                       e.timeshift_minutes * 60 * 2.5 * 2 / 1024.0, cache_dir().c_str());
                    ImGui::PopStyleColor();
                }
            }
            // applies at once (also Cmd + = / - / 0 anywhere)
            float pct = (float)(c_.settings->ui_scale * 100);
            if (ImGui::SliderFloat("Interface size", &pct, 60, 200, "%.0f%%")) {
                const double v = std::round(pct / 5) * 5 / 100.0;
                c_.settings->ui_scale = v;
                e.ui_scale = v;
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) c_.settings->save();
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("100%% is the automatic size for the window. Cmd + = / - / 0 change it anywhere.");
            if (ImGui::SliderInt("Info banner seconds", &e.osd_seconds, 2, 15)) edit_dirty_ = true;
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Recording", nullptr, set_tab_force_ == 2 ? ImGuiTabItemFlags_SetSelected : 0)) {
            ImGui::BeginChild("##stab", ImVec2(0, -foot));
            char rd[512];
            snprintf(rd, sizeof rd, "%s", e.rec_dir.empty() ? default_rec_dir().c_str() : e.rec_dir.c_str());
            if (ImGui::InputText("Folder", rd, sizeof rd)) {
                e.rec_dir = rd;
                edit_dirty_ = true;
            }
            if (ImGui::SliderInt("Start early (s)", &e.pad_before, 0, 600)) edit_dirty_ = true;
            if (ImGui::SliderInt("End late (s)", &e.pad_after, 0, 1800)) edit_dirty_ = true;
            ImGui::PushStyleColor(ImGuiCol_Text, kDim);
            ImGui::TextWrapped("ATSC 1.0 recordings are MPEG-2 transport streams (.ts). ATSC 3.0 recordings are "
                               "fragmented MP4 video plus a separate .audio.mp4 file. Scheduled recordings run "
                               "while the app is open; with one tuner, a recording on another RF channel takes over "
                               "the tuner.");
            ImGui::PopStyleColor();
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Channels", nullptr, set_tab_force_ == 3 ? ImGuiTabItemFlags_SetSelected : 0)) {
            ImGui::BeginChild("##stab", ImVec2(0, -foot));
            ImGui::TextWrapped("%zu channels. Hide channels you never watch; hidden ones are skipped by channel "
                               "up/down and the guide.",
                               c_.channels->size());
            if (ImGui::BeginTable("##chtab", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                                  ImVec2(0, std::max(120 * s, ImGui::GetContentRegionAvail().y - footer_height())))) {
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn("Channel");
                ImGui::TableSetupColumn("Name");
                ImGui::TableSetupColumn("RF");
                ImGui::TableSetupColumn("Show");
                ImGui::TableHeadersRow();
                int i = 0;
                for (auto ch : c_.channels->all()) {
                    ImGui::PushID(i++);
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(ch.number().c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%s%s", ch.name.c_str(),
                                ch.encrypted        ? " (encrypted)"
                                : ch.limit == "broadband" ? " (internet)"
                                                          : "");
                    ImGui::TableNextColumn();
                    ImGui::Text("%d %s", ch.rf, ch.standard == 3 ? "3.0" : "1.0");
                    ImGui::TableNextColumn();
                    bool show = !ch.hidden;
                    if (ImGui::Checkbox("##show", &show)) {
                        ch.hidden = !show;
                        c_.channels->update(ch);
                        c_.channels->save();
                    }
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            if (ImGui::Button("Scan for channels...")) open_panel(P_SCAN);
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("About", nullptr, set_tab_force_ == 4 ? ImGuiTabItemFlags_SetSelected : 0)) {
            ImGui::BeginChild("##stab", ImVec2(0, -foot));
            ImGui::Text("ATSC TV %s (atscrx)", ATSCRX_VERSION);
            ImGui::TextWrapped("ATSC 1.0 and 3.0 receiver for the Airspy Mini. GPL-3.0-or-later. Playback by libmpv, "
                               "interface by Dear ImGui, Roboto font (Apache 2.0).");
            ImGui::Text("Config: %s", config_dir().c_str());
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        set_tab_force_ = -1;
        ImGui::EndTabBar();
    }
    if (gains) {
        Settings& cur = *c_.settings;
        cur.gain_mode = e.gain_mode;
        cur.gain = e.gain;
        cur.lna = e.lna;
        cur.mixer = e.mixer;
        cur.vga = e.vga;
        cur.bias_tee = e.bias_tee;
        c_.engine->apply_gains();
        cur.save();
    }
    if (tuner_restart) edit_dirty_ = true;
    ImGui::Separator();
    const bool need_restart = e.sample_rate != c_.settings->sample_rate || e.serial != c_.settings->serial ||
                              e.virtual_dir != c_.settings->virtual_dir;
    if (ImGui::Button(need_restart ? "Save and restart tuner" : "Save", ImVec2(260 * s, 0))) {
        const std::string last = c_.settings->last_channel, prev = c_.settings->prev_channel;
        *c_.settings = e;
        c_.settings->last_channel = last;
        c_.settings->prev_channel = prev;
        c_.settings->save();
        if (need_restart) {
            std::string err;
            if (!c_.engine->restart(&err)) {
                c_.tuner_error = err;
                toast(err, 6);
            } else {
                c_.tuner_error.clear();
            }
            c_.virtual_tuner = !c_.settings->virtual_dir.empty();
        }
        captions_on_ = c_.settings->captions;
        panel_ = P_NONE;
    }
    ImGui::SameLine();
    if (ImGui::Button("Close")) panel_ = P_NONE;
    ImGui::End();
}

void Ui::draw_scan() {
    const float s = scale_;
    ScanState sc = c_.engine->scan_state();
    panel_begin("##scan", 940 * s, 720 * s, s);
    ImGui::PushFont(f_medium_);
    ImGui::Text("Channel scan");
    ImGui::PopFont();
    // everything below the title scrolls when the display is short
    ImGui::BeginChild("##scanbody", ImVec2(0, 0));
    // the RF channels already in the list
    std::vector<int> known;
    for (auto& c : c_.channels->all())
        if (std::find(known.begin(), known.end(), c.rf) == known.end()) known.push_back(c.rf);
    std::sort(known.begin(), known.end());
    if (!sc.active) {
        int mode = scan_mode_;
        ImGui::RadioButton("All RF channels in a range", &mode, 0);
        ImGui::SameLine();
        ImGui::BeginDisabled(known.empty());
        ImGui::RadioButton("Only the RF channels in my list", &mode, 1);
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::RadioButton("One RF channel", &mode, 2);
        if (mode != scan_mode_) {
            scan_mode_ = mode;
            scan_keep_ = mode != 0;  // a rescan keeps stations that are off the air for the moment
        }
        if (scan_mode_ == 1 && known.empty()) scan_mode_ = 0;
        std::vector<int> rfs;
        if (scan_mode_ == 0) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("From RF");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(140 * s);
            ImGui::InputInt("##from", &scan_first_);
            ImGui::SameLine();
            ImGui::TextUnformatted("to");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(140 * s);
            ImGui::InputInt("##to", &scan_last_);
            scan_first_ = std::max(2, std::min(69, scan_first_));
            scan_last_ = std::max(scan_first_, std::min(69, scan_last_));
            ImGui::SameLine();
            ImGui::TextDisabled("|");
            static const struct {
                const char* name;
                int a, b;
            } presets[] = {{"US (2-36)", 2, 36}, {"VHF (2-13)", 2, 13}, {"UHF (14-36)", 14, 36}, {"All (2-69)", 2, 69}};
            for (auto& p : presets) {
                ImGui::SameLine();
                if (ImGui::SmallButton(p.name)) {
                    scan_first_ = p.a;
                    scan_last_ = p.b;
                }
            }
            for (int rf = scan_first_; rf <= scan_last_; rf++) rfs.push_back(rf);
            text_col(kDim, sfmt("%.0f to %.0f MHz. US stations use RF 2-36 since the 2020 repack.",
                                   rf_center_hz(scan_first_) / 1e6 - 3, rf_center_hz(scan_last_) / 1e6 + 3));
        } else if (scan_mode_ == 1) {
            rfs = known;
            std::string l;
            for (int rf : known) l += (l.empty() ? "RF " : ", ") + std::to_string(rf);
            ImGui::PushTextWrapPos(0);
            ImGui::TextUnformatted(l.c_str());
            ImGui::PopTextWrapPos();
            text_col(kDim, "Refreshes names and subchannels of the stations you already have.");
        } else {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("RF channel");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(140 * s);
            ImGui::InputInt("##one", &scan_one_);
            scan_one_ = std::max(2, std::min(69, scan_one_));
            ImGui::SameLine();
            ImGui::Text("%.1f MHz", rf_center_hz(scan_one_) / 1e6);
            rfs.push_back(scan_one_);
        }
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("When an RF channel has nothing:");
        ImGui::SameLine();
        int keep = scan_keep_ ? 1 : 0;
        ImGui::RadioButton("remove its channels", &keep, 0);
        ImGui::SameLine();
        ImGui::RadioButton("keep them", &keep, 1);
        scan_keep_ = keep == 1;
        text_col(kDim, sfmt("%zu RF channel%s, about %s. Channels on other RF channels stay as they are.", rfs.size(),
                               rfs.size() == 1 ? "" : "s",
                               rfs.size() < 3 ? "a few seconds"
                                              : (format_duration((int)(rfs.size() * 2.5)) + " to " +
                                                 format_duration((int)(rfs.size() * 5.5))).c_str()));
        if (!c_.engine->tuner_running()) {
            text_col(kBad, "Tuner not available: " + c_.tuner_error);
        } else if (ImGui::Button("Start scan", ImVec2(200 * s, 0)) && !rfs.empty()) {
            c_.settings->scan_first = scan_first_;
            c_.settings->scan_last = scan_last_;
            c_.settings->save();
            c_.player->stop();
            live_playing_ = false;
            inspecting_ = false;
            c_.engine->start_scan(rfs, scan_keep_);
        }
        ImGui::SameLine();
        if (ImGui::Button("Close")) {
            panel_ = P_NONE;
            if (!c_.engine->watching() && !c_.engine->inspecting() && c_.channels->size()) channel_step(0);
        }
        ImGui::SameLine();
        if (ImGui::Button(diag_open_ ? "Hide diagnostics" : "Show diagnostics")) diag_show(!diag_open_);
    } else {
        char b[96];
        snprintf(b, sizeof b, "RF %d (%.0f MHz)   %zu of %zu", sc.rf, rf_center_hz(sc.rf) / 1e6, sc.idx + 1, sc.rfs.size());
        ImGui::ProgressBar((float)sc.progress, ImVec2(-1, 0), b);
        std::string eta;
        if (sc.progress > 0.02) eta = "   about " + format_duration((int)(sc.elapsed * (1 - sc.progress) / sc.progress)) + " left";
        ImGui::Text("%s", sc.status.empty() ? "Tuning" : sc.status.c_str());
        ImGui::SameLine();
        text_col(kDim, "   " + format_duration((int)sc.elapsed) + " so far" + eta);
        if (ImGui::Button("Stop scan")) c_.engine->cancel_scan();
        ImGui::SameLine();
        if (ImGui::Button(diag_open_ ? "Hide diagnostics" : "Show diagnostics")) diag_show(!diag_open_);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Watch the spectrum of each RF channel as it is scanned");
    }
    if (sc.done && !sc.active) {
        ImGui::Separator();
        const ImU32 c = sc.cancelled ? kWarn : kGood;
        text_col(c, sfmt("%s: %d channel%s on %zu RF channel%s in %s.", sc.cancelled ? "Stopped" : "Done", sc.total,
                            sc.total == 1 ? "" : "s", sc.found.size(), sc.found.size() == 1 ? "" : "s",
                            format_duration((int)sc.elapsed).c_str()));
        ImGui::SameLine();
        text_col(kDim, sfmt("%d new, %d removed from your list.", sc.added, sc.removed));
    }
    if (!sc.results.empty()) {
        ImGui::Checkbox("Show RF channels with nothing found", &scan_show_empty_);
        if (ImGui::BeginTable("##found", 8, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
            ImGui::TableSetupColumn("RF", 0, 40 * s);
            ImGui::TableSetupColumn("MHz", 0, 52 * s);
            ImGui::TableSetupColumn("Result", 0, 230 * s);
            ImGui::TableSetupColumn("SNR", 0, 70 * s);
            ImGui::TableSetupColumn("Level", 0, 90 * s);
            ImGui::TableSetupColumn("Time", 0, 50 * s);
            ImGui::TableSetupColumn("Channels", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("", 0, 150 * s);
            ImGui::TableHeadersRow();
            int i = 0;
            for (auto& r : sc.results) {
                const bool empty = r.channels == 0;
                if (empty && !scan_show_empty_ && r.standard == -1) continue;
                ImGui::PushID(i++);
                ImGui::TableNextRow();
                const ImU32 dim = r.standard == -1 ? kFaint : kText;
                ImGui::TableNextColumn();
                text_col(dim, std::to_string(r.rf));
                ImGui::TableNextColumn();
                text_col(dim, sfmt("%.0f", r.freq_mhz > 0 ? r.freq_mhz : rf_center_hz(r.rf) / 1e6));
                ImGui::TableNextColumn();
                text_col(r.channels ? kGood : r.standard == -1 ? kFaint : kWarn, r.what);
                ImGui::TableNextColumn();
                text_col(dim, r.standard == -1 ? std::string("-") : sfmt("%.1f dB", r.snr));
                ImGui::TableNextColumn();
                text_col(dim, r.level_dbfs > -119 ? sfmt("%.1f dBFS", r.level_dbfs) : std::string("-"));
                ImGui::TableNextColumn();
                text_col(kFaint, sfmt("%.1f s", r.seconds));
                ImGui::TableNextColumn();
                {
                    std::string nm = r.names;
                    for (size_t k = 0; (k = nm.find(", ", k)) != std::string::npos;) nm.replace(k, 2, "\n");
                    ImGui::TextUnformatted(nm.c_str());
                }
                ImGui::TableNextColumn();
                ImGui::BeginDisabled(sc.active);
                if (r.channels > 0) {
                    if (ImGui::SmallButton("Watch")) {
                        for (auto& c : c_.channels->visible())
                            if (c.rf == r.rf) {
                                panel_ = P_NONE;
                                tune(c);
                                break;
                            }
                    }
                    ImGui::SameLine();
                }
                if (ImGui::SmallButton("Inspect")) inspect(r.rf);
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                    ImGui::SetTooltip("Tune RF %d in the diagnostics window without playing anything", r.rf);
                ImGui::EndDisabled();
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
    }
    ImGui::EndChild();
    ImGui::End();
    // after a scan with nothing playing, start the first channel
    static bool was_active = false;
    if (was_active && !sc.active && sc.done && !c_.engine->watching() && !c_.engine->inspecting() &&
        c_.channels->size() > 0)
        channel_step(0);
    was_active = sc.active;
}

void Ui::delete_recording(const std::string& path) {
    remove(path.c_str());
    if (path.size() > 4 && path.compare(path.size() - 4, 4, ".mp4") == 0) {
        remove((path.substr(0, path.size() - 4) + ".audio.mp4").c_str());
        remove((path.substr(0, path.size() - 4) + ".audio.mka").c_str());
    }
    del_confirm_.clear();
    toast("Deleted " + path.substr(path.rfind('/') + 1), 2.5);
    refresh_recordings();
}

void Ui::recordings_key(SDL_Keycode k) {
    const double t = now_s();
    if (k == SDLK_ESCAPE || k == SDLK_o) {
        panel_ = P_NONE;
        return;
    }
    if (k == SDLK_LEFT || k == SDLK_RIGHT || k == SDLK_TAB) {
        rec_tab_ = rec_tab_ == 0 ? 1 : 0;
        rec_tab_force_ = true;
        rec_sel_ = 0;
        del_confirm_.clear();
        return;
    }
    const int n = rec_tab_ == 0 ? (int)rec_files_.size() : (int)c_.schedule->all().size();
    if (n == 0) return;
    if (k == SDLK_UP) rec_sel_ = (rec_sel_ + n - 1) % n, rec_scroll_ = true;
    else if (k == SDLK_DOWN) rec_sel_ = (rec_sel_ + 1) % n, rec_scroll_ = true;
    else if (k == SDLK_PAGEUP) rec_sel_ = std::max(0, rec_sel_ - 8), rec_scroll_ = true;
    else if (k == SDLK_PAGEDOWN) rec_sel_ = std::min(n - 1, rec_sel_ + 8), rec_scroll_ = true;
    rec_sel_ = std::max(0, std::min(rec_sel_, n - 1));
    if (rec_tab_ == 0) {
        const RecFile f = rec_files_[rec_sel_];
        if (k == SDLK_RETURN || k == SDLK_KP_ENTER || k == SDLK_SPACE) play_recording(f.path);
        else if (k == SDLK_DELETE || k == SDLK_BACKSPACE) {
            if (del_confirm_ == f.path && t < del_until_) delete_recording(f.path);
            else {
                del_confirm_ = f.path;
                del_until_ = t + 3;
                toast("Press Delete again to delete \"" + f.name + "\"", 3);
            }
        }
    } else {
        const Recording r = c_.schedule->all()[rec_sel_];
        if ((k == SDLK_DELETE || k == SDLK_BACKSPACE) && r.state != "recording") {
            c_.schedule->remove(r.id);
            c_.schedule->save();
            toast((r.state == "scheduled" ? "Cancelled \"" : "Removed \"") + r.title + "\"", 2.5);
        }
    }
}

void Ui::draw_recordings() {
    const float s = scale_;
    panel_begin("##recs", 940 * s, 660 * s, s);
    ImGui::PushFont(f_medium_);
    ImGui::Text("Recordings");
    ImGui::PopFont();
    RecState rs = c_.engine->recording();
    if (rs.active) {
        ImGui::PushStyleColor(ImGuiCol_Text, kRec);
        ImGui::Text("Recording \"%s\" on %s: %s, %s", rs.title.c_str(), rs.channel.c_str(),
                    format_duration((int)(now_s() - rs.started)).c_str(), human_size(rs.bytes).c_str());
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (ImGui::SmallButton("Stop")) toggle_record();
    }
    const ImU32 sel_bg = IM_COL32(52, 110, 190, 150);
    const double tnow = now_s();
    if (ImGui::BeginTabBar("##rt")) {
        if (ImGui::BeginTabItem("Recorded", nullptr,
                                rec_tab_force_ && rec_tab_ == 0 ? ImGuiTabItemFlags_SetSelected : 0)) {
            if (!rec_tab_force_) rec_tab_ = 0;
            if (rec_files_.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, kDim);
                ImGui::TextWrapped("No recordings yet. Press R while watching, or pick a program in the guide (G) "
                                   "and press R.");
                ImGui::PopStyleColor();
            } else if (ImGui::BeginTable("##files", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                                         ImVec2(0, -ImGui::GetTextLineHeightWithSpacing() * 1.6f))) {
                ImGui::TableSetupColumn("Name");
                ImGui::TableSetupColumn("Date", ImGuiTableColumnFlags_WidthFixed, 200 * s);
                ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 100 * s);
                ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 170 * s);
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableHeadersRow();
                rec_sel_ = std::max(0, std::min(rec_sel_, (int)rec_files_.size() - 1));
                for (size_t i = 0; i < rec_files_.size(); i++) {
                    const RecFile f = rec_files_[i];
                    ImGui::PushID((int)i);
                    ImGui::TableNextRow();
                    if ((int)i == rec_sel_) {
                        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, sel_bg);
                        if (rec_scroll_) ImGui::SetScrollHereY(0.5f);
                    }
                    ImGui::TableNextColumn();
                    // file names are "<channel> - <title> - <date>"
                    std::string title = f.name, chan;
                    {
                        size_t a = f.name.find(" - "), b = f.name.rfind(" - ");
                        if (a != std::string::npos && b != std::string::npos && b > a) {
                            chan = f.name.substr(0, a);
                            title = f.name.substr(a + 3, b - a - 3);
                        }
                    }
                    const float colw = ImGui::GetContentRegionAvail().x;
                    const ImVec2 rowp = ImGui::GetCursorScreenPos();
                    if (ImGui::Selectable("##row", false,
                                          ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap |
                                              ImGuiSelectableFlags_AllowDoubleClick)) {
                        rec_sel_ = (int)i;
                        if (ImGui::IsMouseDoubleClicked(0)) {
                            play_recording(f.path);
                            ImGui::PopID();
                            break;
                        }
                    }
                    {
                        ImDrawList* dl = ImGui::GetWindowDrawList();
                        std::string tt = trunc_fit(title, colw);
                        dl->AddText(rowp, kText, tt.c_str());
                        if (!chan.empty()) {
                            float tw = ImGui::CalcTextSize(tt.c_str()).x + 12 * s;
                            if (tw < colw - 40 * s)
                                dl->AddText(ImVec2(rowp.x + tw, rowp.y), kDim, trunc_fit(chan, colw - tw).c_str());
                        }
                    }
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(format_time(f.mtime, true).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(human_size(f.size).c_str());
                    ImGui::TableNextColumn();
                    if (ImGui::SmallButton("Play")) {
                        play_recording(f.path);
                        ImGui::PopID();
                        break;
                    }
                    ImGui::SameLine();
                    const bool armed = del_confirm_ == f.path && tnow < del_until_;
                    if (ImGui::SmallButton(armed ? "Really delete?" : "Delete")) {
                        rec_sel_ = (int)i;
                        if (armed) {
                            delete_recording(f.path);
                            ImGui::PopID();
                            break;
                        }
                        del_confirm_ = f.path;
                        del_until_ = tnow + 3;
                    }
                    ImGui::PopID();
                }
                rec_scroll_ = false;
                ImGui::EndTable();
            }
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Scheduled", nullptr,
                                rec_tab_force_ && rec_tab_ == 1 ? ImGuiTabItemFlags_SetSelected : 0)) {
            if (!rec_tab_force_) rec_tab_ = 1;
            auto all = c_.schedule->all();
            if (all.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, kDim);
                ImGui::TextWrapped("Nothing scheduled. In the guide, select a future program and press R.");
                ImGui::PopStyleColor();
            } else if (ImGui::BeginTable("##sched", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                                         ImVec2(0, -ImGui::GetTextLineHeightWithSpacing() * 1.6f))) {
                ImGui::TableSetupColumn("Program");
                ImGui::TableSetupColumn("Channel", ImGuiTableColumnFlags_WidthFixed, 170 * s);
                ImGui::TableSetupColumn("When", ImGuiTableColumnFlags_WidthFixed, 250 * s);
                ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthFixed, 100 * s);
                ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 80 * s);
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableHeadersRow();
                rec_sel_ = std::max(0, std::min(rec_sel_, (int)all.size() - 1));
                for (size_t i = 0; i < all.size(); i++) {
                    const Recording& r = all[i];
                    ImGui::PushID(r.id);
                    ImGui::TableNextRow();
                    if ((int)i == rec_sel_) {
                        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, sel_bg);
                        if (rec_scroll_) ImGui::SetScrollHereY(0.5f);
                    }
                    ImGui::TableNextColumn();
                    if (ImGui::Selectable(r.title.c_str(), false,
                                          ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap))
                        rec_sel_ = (int)i;
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(r.channel_label.c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%s – %s", format_time(r.start, true).c_str(), format_time(r.end).c_str());
                    ImGui::TableNextColumn();
                    ImU32 sc = r.state == "recording" ? kRec : r.state == "done" ? kGood
                               : r.state == "scheduled" ? kText : kWarn;
                    ImGui::PushStyleColor(ImGuiCol_Text, sc);
                    ImGui::TextUnformatted(r.state.c_str());
                    ImGui::PopStyleColor();
                    ImGui::TableNextColumn();
                    if (r.state != "recording" && ImGui::SmallButton(r.state == "scheduled" ? "Cancel" : "Remove")) {
                        c_.schedule->remove(r.id);
                        c_.schedule->save();
                    }
                    ImGui::PopID();
                }
                rec_scroll_ = false;
                ImGui::EndTable();
            }
            ImGui::EndTabItem();
        }
        rec_tab_force_ = false;
        ImGui::EndTabBar();
    }
    ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    ImGui::TextUnformatted(rec_tab_ == 0 ? "Up/Down: select    Enter: play    Delete: delete    Left/Right: tabs    Esc: close"
                                         : "Up/Down: select    Delete: cancel / remove    Left/Right: tabs    Esc: close");
    ImGui::PopStyleColor();
    ImGui::End();
}

void Ui::draw_help() {
    const float s = scale_;
    panel_begin("##help", 780 * s, 0, s);
    ImGui::PushFont(f_medium_);
    ImGui::Text("Keyboard shortcuts");
    ImGui::PopFont();
    static const char* keys[][2] = {
        {"Up / Down, PgUp / PgDn", "Channel up / down"},
        {"0-9 and .", "Enter a channel number (27.1), Enter to tune"},
        {"Backspace or P", "Previous channel"},
        {"L or Tab", "Channel list"},
        {"G", "Program guide (R in the guide records or schedules)"},
        {"I or Enter", "Program info"},
        {"Space", "Pause / play (live TV keeps recording into the pause buffer)"},
        {"Left / Right", "Back 10 s / forward 30 s (live TV and recordings)"},
        {"End", "Back to live"},
        {"C", "Closed captions on / off"},
        {"A", "Next audio track (language / description)"},
        {"[ ], Cmd/Ctrl + Up / Down, wheel", "Volume"},
        {"M", "Mute"},
        {"R", "Record now / stop recording"},
        {"O", "Recordings and schedule"},
        {"S", "Signal meter"},
        {"D", "Diagnostics: spectrum, demodulator, stream, player, log"},
        {"In RF inspection: Up / Down, digits", "Next / previous RF channel, or type one; Esc back to TV"},
        {"Cmd/Ctrl + =  /  -  /  0", "Interface larger / smaller / automatic size"},
        {"Z", "Aspect ratio"},
        {"F or double-click", "Full screen"},
        {"Cmd/Ctrl + ,", "Settings"},
        {"Esc", "Close / leave full screen / back to live TV"},
    };
    // the table scrolls if the display is too short for all of it
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, panel_room(footer_height(), s)));
    ImGui::BeginChild("##keylist", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY);
    // (an auto-sizing child makes tables size to content: the wrapped column must stretch)
    if (ImGui::BeginTable("##keys", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("Key", ImGuiTableColumnFlags_WidthFixed, 300 * s);
        ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch);
        for (auto& k : keys) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushStyleColor(ImGuiCol_Text, kAccent);
            ImGui::TextUnformatted(k[0]);
            ImGui::PopStyleColor();
            ImGui::TableNextColumn();
            ImGui::PushTextWrapPos(0);
            ImGui::TextUnformatted(k[1]);
            ImGui::PopTextWrapPos();
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();
    if (ImGui::Button("Close")) panel_ = P_NONE;
    ImGui::End();
}

void Ui::draw_toasts() {
    ImGuiIO& io = ImGui::GetIO();
    const float s = scale_;
    const double t = now_s();
    while (!toasts_.empty() && toasts_.front().until < t) toasts_.pop_front();
    if (toasts_.empty()) return;
    // Drawn on the foreground layer so they stay above every panel; at the
    // bottom while a panel is open (panel titles are at the top).
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float fs = ImGui::GetFontSize();
    const float pad = 12 * s, gap = 6 * s, maxw = io.DisplaySize.x - 120 * s;
    float w = 0, h = 0;
    for (auto& x : toasts_) {
        ImVec2 sz = font->CalcTextSizeA(fs, FLT_MAX, maxw, x.text.c_str());
        w = std::max(w, sz.x);
        h += sz.y + gap;
    }
    h -= gap;
    const bool bottom = panel_ != P_NONE;
    const float x0 = std::floor((io.DisplaySize.x - w) * 0.5f - pad);
    const float y0 = bottom ? io.DisplaySize.y - 24 * s - h - 2 * pad : 24 * s + top_inset();
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + w + 2 * pad, y0 + h + 2 * pad), IM_COL32(18, 22, 28, 240), 10 * s);
    dl->AddRect(ImVec2(x0, y0), ImVec2(x0 + w + 2 * pad, y0 + h + 2 * pad), IM_COL32(70, 80, 96, 255), 10 * s);
    float y = y0 + pad;
    for (auto& x : toasts_) {
        dl->AddText(font, fs, ImVec2(x0 + pad, y), kText, x.text.c_str(), nullptr, maxw);
        y += font->CalcTextSizeA(fs, FLT_MAX, maxw, x.text.c_str()).y + gap;
    }
}

void Ui::draw_toolbar() {
    ImGuiIO& io = ImGui::GetIO();
    const float s = scale_;
    // one row when there is room, more rows in a narrow window
    const float maxw = io.DisplaySize.x - 40 * s;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 20 * s, 20 * s + top_inset()), ImGuiCond_Always, ImVec2(1, 0));
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(maxw, FLT_MAX));
    ImGui::SetNextWindowBgAlpha(0.8f);
    ImGui::Begin("##toolbar", nullptr, kOverlay | ImGuiWindowFlags_AlwaysAutoResize);
    if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) mouse_until_ = now_s() + 3;
    Flow fl(ImGui::GetCursorScreenPos().x + maxw - 2 * ImGui::GetStyle().WindowPadding.x);
    auto button = [&](const char* label) {
        fl.next(button_w(label));
        return ImGui::Button(label);
    };
    if (button("Guide")) open_panel(P_GUIDE);
    if (button("Channels")) open_panel(P_CHANNELS);
    {
        PlayerState st = c_.player->state();
        const float fh = ImGui::GetFrameHeight();
        // the three transport buttons stay together
        fl.next(fh * 1.5f * 3 + ImGui::GetStyle().ItemSpacing.x * 2);
        if (icon_button("##rew", I_REWIND)) skip(-10);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Back 10 s (Left)");
        ImGui::SameLine();
        if (icon_button("##pp", st.paused ? I_PLAY : I_PAUSE)) c_.player->set_pause(!st.paused);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip(st.paused ? "Play (Space)" : "Pause (Space)");
        ImGui::SameLine();
        if (icon_button("##fwd", I_FORWARD)) skip(30);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Forward 30 s (Right)");
        const bool behind = st.live && st.behind() > 3.0;
        ImGui::BeginDisabled(!behind);
        if (button("Live")) {
            c_.player->go_live();
            show_osd();
        }
        ImGui::EndDisabled();
    }
    RecState rs = c_.engine->recording();
    if (rs.active) ImGui::PushStyleColor(ImGuiCol_Button, col4(kRec));
    if (button(rs.active ? "Stop rec" : "Record")) toggle_record();
    if (rs.active) ImGui::PopStyleColor();
    if (button(captions_on_ ? "CC on" : "CC")) toggle_captions();
    if (button("Audio")) cycle_audio();
    float vol = (float)c_.settings->volume;
    fl.next(120 * s);
    ImGui::SetNextItemWidth(120 * s);
    if (ImGui::SliderFloat("##vol", &vol, 0, 130, c_.settings->muted ? "muted" : "%.0f%%")) {
        c_.settings->volume = vol;
        c_.player->set_volume(vol);
    }
    if (button("Recordings")) open_panel(P_RECORDINGS);
    if (diag_open_) ImGui::PushStyleColor(ImGuiCol_Button, col4(kAccentDim));
    if (button("Diagnostics")) diag_show(!diag_open_);
    if (diag_open_) ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Signal, spectrum, demodulator, stream and player details (D)");
    if (button(c_.is_fullscreen() ? "Window" : "Full screen")) c_.set_fullscreen(!c_.is_fullscreen());
    if (button("Settings")) open_panel(P_SETTINGS);
    if (button("?")) open_panel(P_HELP);
    ImGui::End();
}

void Ui::draw_playback_bar() {
    ImGuiIO& io = ImGui::GetIO();
    const float s = scale_;
    PlayerState st = c_.player->state();
    const float W = std::min(io.DisplaySize.x * 0.9f, 1300 * s);
    ImGui::SetNextWindowPos(ImVec2((io.DisplaySize.x - W) * 0.5f, io.DisplaySize.y - 120 * s));
    ImGui::SetNextWindowSize(ImVec2(W, 0));
    ImGui::Begin("##playbar", nullptr, kOverlay);
    std::string name = file_playing_.substr(file_playing_.rfind('/') + 1);
    ImGui::PushFont(f_medium_);
    ImGui::TextUnformatted(trunc_fit(name, W - 40 * s).c_str());
    ImGui::PopFont();
    if (ImGui::Button(st.paused ? "Play" : "Pause", ImVec2(90 * s, 0))) c_.player->set_pause(!st.paused);
    ImGui::SameLine();
    if (ImGui::Button("-10 s")) c_.player->seek(-10, true);
    ImGui::SameLine();
    if (ImGui::Button("+30 s")) c_.player->seek(30, true);
    ImGui::SameLine();
    // positions relative to the first frame (live recordings keep broadcast timestamps)
    const double t0 = st.start_time > 0 && st.start_time < st.duration ? st.start_time : 0;
    const double len = std::max(0.0, st.duration - t0), at = std::max(0.0, st.time_pos - t0);
    std::string pos = format_duration((int)at) + " / " + format_duration((int)len);
    ImGui::TextUnformatted(pos.c_str());
    ImGui::SameLine();
    float frac = len > 0 ? (float)std::min(1.0, at / len) : 0.f;
    ImGui::SetNextItemWidth(std::max(80 * s, W - ImGui::GetCursorPosX() - 170 * s));
    ImGui::SliderFloat("##seek", &frac, 0, 1, "");
    if (ImGui::IsItemDeactivatedAfterEdit() && len > 0) c_.player->seek(t0 + frac * len, false);
    ImGui::SameLine();
    if (ImGui::Button("Live TV", ImVec2(130 * s, 0))) back_to_live();
    ImGui::End();
}

}  // namespace tv
