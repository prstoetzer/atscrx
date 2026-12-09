// SPDX-License-Identifier: GPL-3.0-or-later
// The diagnostics window (D): what the receiver sees, layer by layer, from
// the antenna input to the player, plus RF inspection (tuning an RF channel
// without playing anything) and a text report of all of it.
#include "ui.h"
#include "ui_common.h"

#include "atsc3_phy.h"
#include "imgui_internal.h"

#include <SDL_opengl.h>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <cstring>
#include <ctime>

namespace tv {

using namespace uic;

namespace {

// outer height of a table with a header, n rows and a horizontal scroll bar
float table_h(size_t rows) {
    const float row = ImGui::GetTextLineHeight() + ImGui::GetStyle().CellPadding.y * 2;
    return row * (float)(rows + 1) + ImGui::GetStyle().ScrollbarSize + 4;
}

std::string thousands(uint64_t v) {
    std::string s = std::to_string(v);
    for (int i = (int)s.size() - 3; i > 0; i -= 3) s.insert((size_t)i, ",");
    return s;
}

std::string ip_text(uint32_t ip) {
    return sfmt("%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}

std::string clock_text(double unix_t, bool ms) {
    const time_t t = (time_t)unix_t;
    struct tm lt;
    localtime_r(&t, &lt);
    char b[48];
    strftime(b, sizeof b, "%H:%M:%S", &lt);
    if (!ms) return b;
    return sfmt("%s.%03d", b, (int)((unix_t - std::floor(unix_t)) * 1000));
}

// ---------------------------------------------------------------------------
// plots: a framed area with grid lines and tick labels, in data coordinates
struct Plot {
    ImDrawList* dl = nullptr;
    ImFont* font = nullptr;
    float fs = 13, s = 1;
    ImVec2 a, b;  // the plotting area on screen
    double x0 = 0, x1 = 1, y0 = 0, y1 = 1;
    bool inside = false;  // mouse over the plotting area
    ImVec2 mouse;
    ImVec2 at(double x, double y) const {
        return ImVec2(a.x + (float)((x - x0) / (x1 - x0)) * (b.x - a.x),
                      b.y - (float)((y - y0) / (y1 - y0)) * (b.y - a.y));
    }
    double mx() const { return x0 + (double)(mouse.x - a.x) / (double)(b.x - a.x) * (x1 - x0); }
    double my() const { return y0 + (double)(b.y - mouse.y) / (double)(b.y - a.y) * (y1 - y0); }
};

double nice_step(double range, double ticks) {
    if (!(range > 0) || !(ticks > 0)) return 1;
    const double raw = range / ticks;
    const double p = std::pow(10.0, std::floor(std::log10(raw)));
    const double m = raw / p;
    return (m < 1.5 ? 1 : m < 3.5 ? 2 : m < 7.5 ? 5 : 10) * p;
}

// printf format with enough decimals for ticks "step" apart
const char* tick_fmt(double step, char* buf, size_t n, const char* suffix = "") {
    const int dec = std::max(0, std::min(4, (int)-std::floor(std::log10(step) + 1e-9)));
    snprintf(buf, n, "%%.%df%s", dec, suffix);
    return buf;
}

template <class F>
void each_tick(double lo, double hi, double step, F f) {
    const long i0 = (long)std::ceil(lo / step - 1e-6), i1 = (long)std::floor(hi / step + 1e-6);
    for (long i = i0; i <= i1 && i - i0 < 200; i++) {
        const double v = (double)i * step;
        f(std::fabs(v) < step * 1e-6 ? 0.0 : v);
    }
}

Plot plot_begin(const char* id, float w, float h, double x0, double x1, double y0, double y1, const char* xfmt,
                const char* yfmt, ImFont* font, float s) {
    Plot p;
    p.font = font;
    p.fs = fpx(font);
    p.s = s;
    if (w <= 0) w = ImGui::GetContentRegionAvail().x;
    w = std::max(w, 80 * s);
    const ImVec2 o = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton(id, ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    p.mouse = ImGui::GetIO().MousePos;
    p.dl = ImGui::GetWindowDrawList();
    if (!(x1 > x0)) x1 = x0 + 1;
    if (!(y1 > y0)) y1 = y0 + 1;
    p.x0 = x0;
    p.x1 = x1;
    p.y0 = y0;
    p.y1 = y1;
    char b[64], yfb[16], xfb[16];
    const double ys = nice_step(y1 - y0, std::max(2.0, (double)(h / (p.fs * 2.4f))));
    if (!yfmt) yfmt = tick_fmt(ys, yfb, sizeof yfb);
    float lw = 0;
    each_tick(y0, y1, ys, [&](double y) {
        snprintf(b, sizeof b, yfmt, y);
        lw = std::max(lw, font->CalcTextSizeA(p.fs, FLT_MAX, 0, b).x);
    });
    p.a = ImVec2(std::floor(o.x + lw + 7 * s), std::floor(o.y + p.fs * 0.5f));
    p.b = ImVec2(std::floor(o.x + w - 4 * s), std::floor(o.y + h - p.fs - 5 * s));
    if (p.b.y < p.a.y + 10) p.b.y = p.a.y + 10;
    p.dl->AddRectFilled(p.a, p.b, IM_COL32(6, 9, 14, 225));
    const ImU32 grid = IM_COL32(255, 255, 255, 20), lab = IM_COL32(140, 150, 165, 255);
    each_tick(y0, y1, ys, [&](double y) {
        const float py = p.at(x0, y).y;
        p.dl->AddLine(ImVec2(p.a.x, py), ImVec2(p.b.x, py), grid);
        snprintf(b, sizeof b, yfmt, y);
        const ImVec2 ts = font->CalcTextSizeA(p.fs, FLT_MAX, 0, b);
        p.dl->AddText(font, p.fs, ImVec2(p.a.x - 4 * s - ts.x, py - ts.y * 0.5f), lab, b);
    });
    const double xs = nice_step(x1 - x0, std::max(2.0, (double)((p.b.x - p.a.x) / (p.fs * 5.0f))));
    if (!xfmt) xfmt = tick_fmt(xs, xfb, sizeof xfb);
    each_tick(x0, x1, xs, [&](double x) {
        const float px = p.at(x, y0).x;
        p.dl->AddLine(ImVec2(px, p.a.y), ImVec2(px, p.b.y), grid);
        snprintf(b, sizeof b, xfmt, x);
        const ImVec2 ts = font->CalcTextSizeA(p.fs, FLT_MAX, 0, b);
        const float tx = std::max(o.x, std::min(px - ts.x * 0.5f, o.x + w - ts.x));
        p.dl->AddText(font, p.fs, ImVec2(tx, p.b.y + 3 * s), lab, b);
    });
    p.dl->AddRect(p.a, p.b, IM_COL32(80, 90, 105, 200));
    p.dl->PushClipRect(p.a, p.b, true);
    p.inside = hovered && p.mouse.x >= p.a.x && p.mouse.x <= p.b.x && p.mouse.y >= p.a.y && p.mouse.y <= p.b.y;
    return p;
}

void plot_end(const Plot& p) {
    if (p.inside) p.dl->AddLine(ImVec2(p.mouse.x, p.a.y), ImVec2(p.mouse.x, p.b.y), IM_COL32(255, 255, 255, 70));
    p.dl->PopClipRect();
}

enum { D_MINMAX, D_MAX, D_MEAN };
// v[i] drawn at x = xa + (xb - xa) * i / (n - 1); NaN leaves a gap. More
// points than pixels are reduced per pixel column.
void plot_series(const Plot& p, const float* v, int n, double xa, double xb, ImU32 col, float thick = 1.5f,
                 int dec = D_MINMAX) {
    if (n < 2) return;
    const int cols = std::max(2, (int)(p.b.x - p.a.x));
    std::vector<ImVec2> pts;
    auto flush = [&]() {
        if (pts.size() >= 2) p.dl->AddPolyline(pts.data(), (int)pts.size(), col, 0, thick);
        pts.clear();
    };
    auto xof = [&](double i) { return xa + (xb - xa) * i / (n - 1); };
    if (n <= cols * 2) {
        for (int i = 0; i < n; i++) {
            if (std::isnan(v[i])) {
                flush();
                continue;
            }
            pts.push_back(p.at(xof(i), v[i]));
        }
    } else {
        for (int c = 0; c < cols; c++) {
            const int i0 = (int)((int64_t)c * n / cols);
            const int i1 = std::max(i0 + 1, (int)((int64_t)(c + 1) * n / cols));
            float lo = FLT_MAX, hi = -FLT_MAX;
            double sum = 0;
            int cnt = 0;
            for (int i = i0; i < i1 && i < n; i++) {
                if (std::isnan(v[i])) continue;
                lo = std::min(lo, v[i]);
                hi = std::max(hi, v[i]);
                sum += v[i];
                cnt++;
            }
            if (!cnt) {
                flush();
                continue;
            }
            const double x = xof((i0 + i1 - 1) * 0.5);
            if (dec == D_MAX) pts.push_back(p.at(x, hi));
            else if (dec == D_MEAN) pts.push_back(p.at(x, sum / cnt));
            else {
                pts.push_back(p.at(x, hi));
                pts.push_back(p.at(x, lo));
            }
        }
    }
    flush();
}

void plot_vline(const Plot& p, double x, ImU32 col, const char* label = nullptr, bool dashed = false) {
    const float px = std::floor(p.at(x, p.y0).x) + 0.5f;
    if (px < p.a.x - 1 || px > p.b.x + 1) return;
    if (dashed) {
        for (float y = p.a.y; y < p.b.y; y += 8 * p.s)
            p.dl->AddLine(ImVec2(px, y), ImVec2(px, std::min(p.b.y, y + 4 * p.s)), col);
    } else {
        p.dl->AddLine(ImVec2(px, p.a.y), ImVec2(px, p.b.y), col);
    }
    if (label) p.dl->AddText(p.font, p.fs, ImVec2(px + 3 * p.s, p.a.y + 2 * p.s), col, label);
}

void plot_hline(const Plot& p, double y, ImU32 col) {
    const float py = std::floor(p.at(p.x0, y).y) + 0.5f;
    if (py < p.a.y - 1 || py > p.b.y + 1) return;
    p.dl->AddLine(ImVec2(p.a.x, py), ImVec2(p.b.x, py), col);
}

// legend entry drawn as text after a coloured square
void legend(const char* txt, ImU32 col) {
    const float h = ImGui::GetTextLineHeight();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    dl->AddRectFilled(ImVec2(p.x, p.y + h * 0.3f), ImVec2(p.x + h * 0.4f, p.y + h * 0.7f), col);
    ImGui::Dummy(ImVec2(h * 0.55f, h));
    ImGui::SameLine(0, 0);
    text_col(kDim, txt);
}

// waterfall colours: dark blue through cyan and yellow to red
uint32_t heat(float t) {
    static const float st[][4] = {{0.00f, 0, 0, 8},       {0.18f, 0, 10, 95},    {0.38f, 0, 95, 210},
                                  {0.56f, 0, 200, 210},  {0.72f, 120, 235, 70}, {0.86f, 255, 215, 0},
                                  {1.00f, 255, 60, 30}};
    t = std::max(0.f, std::min(1.f, t));
    int i = 0;
    while (i < 5 && t > st[i + 1][0]) i++;
    const float f = (t - st[i][0]) / (st[i + 1][0] - st[i][0]);
    auto mix = [&](int c) { return (int)(st[i][c] + f * (st[i + 1][c] - st[i][c])); };
    return IM_COL32(mix(1), mix(2), mix(3), 255);
}

// two-column property tables
bool kv_begin(const char* id, float label_w) {
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) return false;
    ImGui::TableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed, label_w);
    ImGui::TableSetupColumn("v", ImGuiTableColumnFlags_WidthStretch);
    return true;
}
void kv(const char* k, const std::string& v, ImU32 col = 0) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    text_col(kDim, k);
    ImGui::TableNextColumn();
    ImGui::PushTextWrapPos(0);
    if (col) text_col(col, v);
    else ImGui::TextUnformatted(v.c_str());
    ImGui::PopTextWrapPos();
}

void section(ImFont* f, const char* title) {
    ImGui::Spacing();
    ImGui::PushFont(f);
    text_col(kAccent, title);
    ImGui::PopFont();
}

void note(const char* t) {
    ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(t);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

// ---- ATSC 3.0 field names
const char* fft_name(int c) { return c == 0 ? "8K" : c == 1 ? "16K" : c == 2 ? "32K" : "?"; }
const char* fec_name(int t) {
    static const char* n[] = {"BCH + 16K LDPC", "BCH + 64K LDPC", "CRC + 16K LDPC", "CRC + 64K LDPC", "16K LDPC",
                              "64K LDPC"};
    return t >= 0 && t <= 5 ? n[t] : "?";
}
const char* ti_name(int t) { return t == 0 ? "none" : t == 1 ? "convolutional" : t == 2 ? "hybrid" : "?"; }
const char* bw_name(int b) { return b == 0 ? "6 MHz" : b == 1 ? "7 MHz" : b == 2 ? "8 MHz" : "more than 8 MHz"; }
std::string mttn_text(int x) {
    if (x >= 31) return "reserved (31)";
    int ms = x < 8 ? 50 * x + 50 : x < 16 ? 100 * (x - 8) + 500 : x < 24 ? 200 * (x - 16) + 1300 : 400 * (x - 24) + 2900;
    return sfmt("%d ms (code %d)", ms, x);
}
const char* papr_name(int p) {
    return p == 0 ? "none" : p == 1 ? "tone reservation" : p == 2 ? "active constellation extension" : "TR and ACE";
}
const char* miso_name(int m) { return m == 0 ? "off" : m == 1 ? "64 taps" : m == 2 ? "256 taps" : "?"; }
const char* category_name(int c) {
    switch (c) {
        case 1: return "linear A/V";
        case 2: return "audio only";
        case 3: return "app-based";
        case 4: return "ESG";
        case 5: return "EAS";
        case 6: return "DRM data";
        default: return "other";
    }
}
const char* vct_type_name(int t) {
    switch (t) {
        case 0x02: return "TV";
        case 0x03: return "audio";
        case 0x04: return "data";
        case 0x05: return "software download";
        case 0x06: return "small screen";
        case 0x07: return "parameterized";
        case 0x08: return "non-real-time";
        case 0x09: return "extended parameterized";
        default: return "?";
    }
}
double gi_us(int gi, double rate) { return rate > 0 ? atscrx::a3::gi_samples(gi) / rate * 1e6 : 0; }

std::string channel_layout(uint64_t mask, int channels) {
    if (channels == 1) return "mono";
    if (channels == 2) return "stereo";
    if (channels == 6) return "5.1";
    if (channels == 8) return "7.1";
    return sfmt("%d channels (mask 0x%llx)", channels, (unsigned long long)mask);
}

}  // namespace

// ===========================================================================
// state
void Ui::diag_show(bool on) {
    if (on == diag_open_) return;
    diag_open_ = on;
    c_.engine->set_diag(on);
    c_.settings->diag_open = on;
    if (on) {
        diag_snap_t_ = diag_props_t_ = diag_eng_t_ = 0;
        spec_seq_ = ~0ull;
        spec_peak_.clear();
        plp_prev_.clear();
        plp_mbps_.clear();
        if (diag_tab_force_ < 0) diag_tab_force_ = c_.settings->diag_tab;
    }
}

void Ui::diag_sample() {
    const double t = now_s();
    const double dt = t - diag_hist_t_;
    if (dt < 0.5) return;
    diag_hist_t_ = t;
    SignalInfo sig = c_.engine->signal();
    if (sig.rf != h_rf_ || sig.packets < h_pk0_ || sig.errors < h_err0_) {
        // retuned: start the histories over
        h_rf_ = sig.rf;
        h_snr_.v.clear();
        h_level_.v.clear();
        h_err_.v.clear();
        h_rate_.v.clear();
        h_err0_ = sig.errors;
        h_pk0_ = sig.packets;
    }
    const bool replay = sig.detail.rfind("virtual: ", 0) == 0;  // demodulated data: no RF
    const bool rx = (sig.standard == 1 || sig.standard == 3) && !replay;
    h_snr_.add(rx && (sig.locked || sig.snr_db > 0) ? (float)sig.snr_db : NAN);
    h_level_.add(sig.level_dbfs > -119 ? (float)sig.level_dbfs : NAN);
    h_err_.add(dt < 5 ? (float)((double)(sig.errors - h_err0_) / dt) : 0.f);
    h_err0_ = sig.errors;
    h_pk0_ = sig.packets;
    h_rate_.add((float)c_.engine->mux_mbps());
}

void Ui::diag_refresh() {
    if (diag_freeze_) return;
    const double t = now_s();
    if (t - diag_snap_t_ > 0.09) {
        const bool engine_too = t - diag_eng_t_ > 0.24 || de_.rf != dt_.sig.rf;
        if (engine_too) diag_eng_t_ = t;
        diag_snap_t_ = t;
        TunerDiag nd = c_.engine->tuner_diag();
        if (nd.spec_seq != spec_seq_ && !nd.spectrum_db.empty()) {
            spec_seq_ = nd.spec_seq;
            waterfall_push(nd.spectrum_db);
            if (spec_peak_hold_) {
                if (spec_peak_.size() != nd.spectrum_db.size()) spec_peak_ = nd.spectrum_db;
                for (size_t i = 0; i < spec_peak_.size(); i++) spec_peak_[i] = std::max(spec_peak_[i], nd.spectrum_db[i]);
            }
        }
        if (nd.sig.rf != dt_.sig.rf) {
            plp_prev_.clear();
            plp_mbps_.clear();
            spec_peak_.clear();
        }
        // decoded rate of each PLP
        if (nd.demod == 3 && nd.a3.valid) {
            for (auto& p : nd.a3.plps) {
                auto it = plp_prev_.find(p.id);
                if (it == plp_prev_.end() || p.blocks_ok < it->second.first) {
                    plp_prev_[p.id] = {p.blocks_ok, t};
                } else if (t - it->second.second >= 0.9) {
                    const double bits = (double)(p.blocks_ok - it->second.first) *
                                        atscrx::a3::payload_bits(p.fec_type, p.cod);
                    plp_mbps_[p.id] = bits / (t - it->second.second) / 1e6;
                    it->second = {p.blocks_ok, t};
                }
            }
        }
        dt_ = std::move(nd);
        if (engine_too) de_ = c_.engine->diag();
    }
    if (t - diag_props_t_ > 0.5) {
        diag_props_t_ = t;
        dprops_ = c_.player->diag_props();
    }
}

// ===========================================================================
// RF inspection: tune an RF channel with nothing playing
void Ui::inspect(int rf) {
    rf = std::max(2, std::min(69, rf));
    if (!c_.engine->tuner_running()) {
        toast("Tuner not available" + (c_.tuner_error.empty() ? std::string() : ": " + c_.tuner_error), 5);
        return;
    }
    std::string why;
    if (!file_playing_.empty()) file_playing_.clear();
    if (!c_.engine->inspect_rf(rf, &why)) {
        toast(why, 4);
        return;
    }
    c_.player->stop();
    live_playing_ = false;
    inspecting_ = true;
    inspect_rf_ = rf;
    tuned_at_ = now_s();
    if (panel_ != P_NONE) panel_ = P_NONE;
    diag_show(true);
}

void Ui::end_inspect() {
    inspecting_ = false;
    Channel ch;
    if (!c_.settings->last_channel.empty() && c_.channels->find(c_.settings->last_channel, ch)) tune(ch);
    else if (c_.channels->size() > 0) channel_step(0);
    else c_.engine->stop_watching();
}

void Ui::draw_inspect_banner() {
    ImGuiIO& io = ImGui::GetIO();
    const float s = scale_;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, 18 * s + top_inset()), ImGuiCond_Always, ImVec2(0.5f, 0));
    ImGui::SetNextWindowBgAlpha(0.88f);
    ImGui::Begin("##inspect", nullptr, kOverlay | ImGuiWindowFlags_AlwaysAutoResize);
    if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) mouse_until_ = now_s() + 3;
    const SignalInfo sig = c_.engine->signal();
    badge("INSPECT", kWarn);
    ImGui::SameLine();
    ImGui::PushFont(f_medium_);
    ImGui::Text("RF %d", inspect_rf_);
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    const char* stdn = sig.standard == 1 ? "ATSC 1.0" : sig.standard == 3 ? "ATSC 3.0"
                       : sig.standard == -1 ? "no signal" : "looking...";
    ImGui::Text("%.1f MHz  %s", rf_center_hz(inspect_rf_) / 1e6, stdn);
    if (sig.standard == 1 || sig.standard == 3) {
        ImGui::SameLine();
        text_col(sig.locked ? kGood : kWarn, sfmt("SNR %.1f dB", sig.snr_db));
    }
    ImGui::SameLine();
    if (ImGui::ArrowButton("##rfdn", ImGuiDir_Left)) inspect(inspect_rf_ - 1);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Previous RF channel (Down)");
    ImGui::SameLine();
    if (ImGui::ArrowButton("##rfup", ImGuiDir_Right)) inspect(inspect_rf_ + 1);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Next RF channel (Up)");
    ImGui::SameLine();
    if (ImGui::Button("Back to TV")) end_inspect();
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Esc");
    ImGui::End();
}

// ===========================================================================
// waterfall: one texture, newest line at the top
void Ui::waterfall_push(const std::vector<float>& spec) {
    const int W = 512, H = 200;
    bool fresh = false;
    if (wf_w_ != W || wf_rows_ != H) {
        wf_w_ = W;
        wf_rows_ = H;
        wf_img_.assign((size_t)W * H, IM_COL32(0, 0, 8, 255));
        wf_head_ = 0;
        fresh = true;
    }
    const int n = (int)spec.size();
    if (n < 2) return;
    if (wf_auto_) {
        // levels follow the noise floor (low percentile) and the peak
        std::vector<float> v(spec);
        std::nth_element(v.begin(), v.begin() + n / 5, v.end());
        const float floor_db = v[(size_t)n / 5];
        const float peak = *std::max_element(spec.begin(), spec.end());
        const float lo = floor_db - 6, hi = std::max(peak + 3, lo + 20);
        const float k = fresh || wf_rf_ != dt_.sig.rf ? 1.0f : 0.1f;
        wf_rf_ = dt_.sig.rf;
        wf_lo_ += k * (lo - wf_lo_);
        wf_hi_ += k * (hi - wf_hi_);
    }
    wf_head_ = (wf_head_ + wf_rows_ - 1) % wf_rows_;
    uint32_t* row = &wf_img_[(size_t)wf_head_ * W];
    const float span = std::max(1.f, wf_hi_ - wf_lo_);
    for (int x = 0; x < W; x++) {
        const int i0 = (int)((int64_t)x * n / W), i1 = std::max(i0 + 1, (int)((int64_t)(x + 1) * n / W));
        float m = -300;
        for (int i = i0; i < i1 && i < n; i++) m = std::max(m, spec[(size_t)i]);
        row[x] = heat((m - wf_lo_) / span);
    }
    wf_dirty_ = true;
}

void Ui::waterfall_draw(float x0, float x1, float h) {
    const ImVec2 o = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(ImGui::GetContentRegionAvail().x, h));
    if (wf_img_.empty()) return;
    if (!wf_tex_) {
        GLuint t = 0;
        glGenTextures(1, &t);
        GLint prev = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, (GLuint)prev);
        wf_tex_ = t;
        wf_dirty_ = true;
    }
    if (wf_dirty_) {
        wf_dirty_ = false;
        wf_lin_.resize(wf_img_.size());
        for (int r = 0; r < wf_rows_; r++)
            memcpy(&wf_lin_[(size_t)r * wf_w_], &wf_img_[(size_t)((wf_head_ + r) % wf_rows_) * wf_w_],
                   (size_t)wf_w_ * 4);
        GLint prev = 0, align = 4, rowlen = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev);
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &align);
        glGetIntegerv(GL_UNPACK_ROW_LENGTH, &rowlen);
        glBindTexture(GL_TEXTURE_2D, wf_tex_);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, wf_w_, wf_rows_, 0, GL_RGBA, GL_UNSIGNED_BYTE, wf_lin_.data());
        glPixelStorei(GL_UNPACK_ALIGNMENT, align);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, rowlen);
        glBindTexture(GL_TEXTURE_2D, (GLuint)prev);
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 a(x0, o.y), b(x1, o.y + h);
    dl->AddImage((ImTextureID)(uintptr_t)wf_tex_, a, b);
    dl->AddRect(a, b, IM_COL32(80, 90, 105, 200));
    // time labels (about ten lines a second)
    const float fs = fpx(f_small_);
    for (int sec = 5; sec * 10 < wf_rows_; sec += 5) {
        const float y = o.y + h * (float)(sec * 10) / (float)wf_rows_;
        dl->AddLine(ImVec2(x0 - 4 * scale_, y), ImVec2(x0, y), IM_COL32(140, 150, 165, 255));
        const std::string t = sfmt("%ds", sec);
        const ImVec2 ts = f_small_->CalcTextSizeA(fs, FLT_MAX, 0, t.c_str());
        dl->AddText(f_small_, fs, ImVec2(x0 - 6 * scale_ - ts.x, y - ts.y * 0.5f), IM_COL32(140, 150, 165, 255),
                    t.c_str());
    }
}

// ===========================================================================
// the window
void Ui::draw_diag() {
    ImGuiIO& io = ImGui::GetIO();
    const float s = scale_;
    Settings& set = *c_.settings;
    const ImVec2 disp = io.DisplaySize;
    ImVec2 size(set.diag_w > 0 ? (float)set.diag_w : std::min(800 * s, disp.x * 0.64f),
                set.diag_h > 0 ? (float)set.diag_h : std::min(720 * s, disp.y - 110 * s));
    size.x = std::min(size.x, disp.x);
    size.y = std::min(size.y, disp.y);
    // default: right-hand side, below the toolbar
    ImVec2 pos(set.diag_x >= 0 ? (float)set.diag_x : disp.x - size.x - 16 * s,
               set.diag_y >= 0 ? (float)set.diag_y : 76 * s + top_inset());
    pos.x = std::max(0.f, std::min(pos.x, disp.x - 100 * s));
    pos.y = std::max(0.f, std::min(pos.y, disp.y - 40 * s));
    ImGui::SetNextWindowPos(pos, ImGuiCond_Appearing);
    ImGui::SetNextWindowSize(size, ImGuiCond_Appearing);
    // never larger than the display
    ImGui::SetNextWindowSizeConstraints(ImVec2(std::min(420 * s, disp.x), std::min(220 * s, disp.y)), disp);
    ImGui::SetNextWindowBgAlpha((float)set.diag_alpha);
    bool open = true;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    const bool vis = ImGui::Begin("Diagnostics###diag", &open,
                                  ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                                      ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::PopStyleVar();
    // behind the panels, menus and toolbar; above the video
    ImGui::BringWindowToDisplayBack(ImGui::GetCurrentWindow());
    {
        // keep all of it on the display (the app window may have shrunk)
        const ImVec2 p = ImGui::GetWindowPos(), sz = ImGui::GetWindowSize();
        const ImVec2 q(std::max(0.f, std::min(p.x, disp.x - std::min(sz.x, disp.x))),
                       std::max(0.f, std::min(p.y, disp.y - std::min(sz.y, disp.y))));
        if (q.x != p.x || q.y != p.y) ImGui::SetWindowPos(q);
    }
    // an inspector: smaller text and tighter spacing than the TV panels
    ImGui::PushFont(f_small_);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(7 * s, 3 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8 * s, 5 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(5 * s, 2 * s));
    diag_hovered_ = ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows) ||
                    (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && ImGui::IsAnyItemActive());
    if (vis) {
        const ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
        set.diag_x = wp.x;
        set.diag_y = wp.y;
        set.diag_w = ws.x;
        set.diag_h = ws.y;
        diag_header();
        if (ImGui::BeginTabBar("##dtabs", ImGuiTabBarFlags_FittingPolicyScroll)) {
            static const char* names[DT_COUNT] = {"Overview", "RF", "Demodulator", "Stream", "Player", "Log"};
            for (int i = 0; i < DT_COUNT; i++) {
                const ImGuiTabItemFlags f = diag_tab_force_ == i ? ImGuiTabItemFlags_SetSelected : 0;
                if (!ImGui::BeginTabItem(names[i], nullptr, f)) continue;
                set.diag_tab = i;
                ImGui::BeginChild("##dtab", ImVec2(0, 0), ImGuiChildFlags_None,
                                  i == DT_LOG ? ImGuiWindowFlags_NoScrollbar : 0);
                if (diag_scroll_req_ >= 0) {
                    ImGui::SetScrollY(diag_scroll_req_ * scale_);
                    diag_scroll_req_ = -1;
                }
                switch (i) {
                    case DT_OVERVIEW: diag_overview(); break;
                    case DT_RF: diag_rf(); break;
                    case DT_DEMOD: diag_demod(); break;
                    case DT_STREAM: diag_stream(); break;
                    case DT_PLAYER: diag_player(); break;
                    case DT_LOG: diag_log(); break;
                    default: break;
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            diag_tab_force_ = -1;
            ImGui::EndTabBar();
        }
    }
    ImGui::PopStyleVar(3);
    ImGui::PopFont();
    ImGui::End();
    if (!open) diag_show(false);
}

void Ui::diag_header() {
    const float s = scale_;
    const SignalInfo sig = c_.engine->signal();
    const bool rx = sig.standard == 1 || sig.standard == 3;
    if (sig.rf <= 0) badge("IDLE", kFaint);
    else if (sig.locked) badge("LOCKED", kGood);
    else if (sig.standard == -1) badge("NO SIGNAL", kBad);
    else badge(rx ? "NO LOCK" : "SEARCHING", kWarn);
    ImGui::SameLine();
    std::string line;
    if (sig.rf > 0) {
        const char* stdn = sig.standard == 1 ? "ATSC 1.0" : sig.standard == 3 ? "ATSC 3.0"
                           : sig.standard == -1 ? "nothing found" : "detecting";
        line = sfmt("RF %d   %.1f MHz   %s", sig.rf, sig.freq_hz / 1e6, stdn);
        if (rx && sig.detail.rfind("virtual: ", 0) != 0) line += sfmt("   SNR %.1f dB", sig.snr_db);
        const double mb = c_.engine->mux_mbps();
        if (mb > 0.005) line += sfmt("   %.2f Mb/s", mb);
        line += "   " + format_duration((int)sig.since_tune);
    } else {
        line = "Tuner idle";
    }
    ImGui::TextUnformatted(line.c_str());
    if (diag_freeze_) {
        ImGui::SameLine();
        badge("FROZEN", kAccent);
    }
    if (c_.engine->inspecting()) {
        ImGui::AlignTextToFramePadding();
        text_col(kWarn, "Inspecting: nothing is playing");
        ImGui::SameLine();
        if (ImGui::ArrowButton("##hrfdn", ImGuiDir_Left)) inspect(inspect_rf_ - 1);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Previous RF channel (Down)");
        ImGui::SameLine();
        if (ImGui::ArrowButton("##hrfup", ImGuiDir_Right)) inspect(inspect_rf_ + 1);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Next RF channel (Up)");
        ImGui::SameLine();
        if (ImGui::SmallButton("Back to TV")) end_inspect();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Esc");
    } else if (c_.engine->watching()) {
        Channel ch = c_.engine->current();
        text_col(kDim, "Watching " + ch.number() + " " + ch.name);
    } else if (c_.engine->scan_state().active) {
        text_col(kDim, "Channel scan running");
    } else {
        text_col(kDim, "Nothing tuned");
    }
    ImGui::Checkbox("Freeze", &diag_freeze_);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Stop updating the tabs to look at a moment closely");
    ImGui::SameLine();
    if (ImGui::Button("Copy report")) {
        if (diag_freeze_ == false) {
            dt_ = c_.engine->tuner_diag();
            de_ = c_.engine->diag();
        }
        ImGui::SetClipboardText(diag_report().c_str());
        toast("Diagnostics report copied to the clipboard", 2.5);
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Everything in these tabs as text, for a bug report or notes");
    ImGui::SameLine();
    if (ImGui::Button("Save report")) {
        std::string where;
        if (diag_save_report("", &where)) toast("Report saved: " + where, 6);
        else toast("Could not save the report: " + where, 6);
    }
    ImGui::SameLine();
    float a = (float)c_.settings->diag_alpha;
    ImGui::SetNextItemWidth(150 * s);
    if (ImGui::SliderFloat("##alpha", &a, 0.3f, 1.0f, "opacity %.2f")) c_.settings->diag_alpha = a;
    ImGui::Spacing();
}

void Ui::diag_tuning() {
    const float s = scale_;
    const bool insp = c_.engine->inspecting();
    const int tuned = c_.engine->signal().rf;
    if (!insp && tuned > 0 && tuned != tuning_rf_seen_) inspect_rf_ = tuned;
    tuning_rf_seen_ = tuned;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("RF channel");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(130 * s);
    int rf = inspect_rf_;
    if (ImGui::InputInt("##irf", &rf, 1, 5, ImGuiInputTextFlags_EnterReturnsTrue)) {
        rf = std::max(2, std::min(69, rf));
        inspect_rf_ = rf;
        if (insp) inspect(rf);
    }
    inspect_rf_ = std::max(2, std::min(69, rf));
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::Text("%.1f MHz", rf_center_hz(inspect_rf_) / 1e6);
    ImGui::SameLine();
    if (!insp) {
        if (ImGui::Button("Inspect")) inspect(inspect_rf_);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Tune this RF channel without playing anything: for aiming the antenna or looking at a "
                              "channel that is not in the list. Up / Down then step through the RF channels.");
    } else {
        if (ImGui::Button("Back to TV")) end_inspect();
    }
    ImGui::SameLine();
    if (ImGui::Button("Scan...")) {
        if (panel_ != P_SCAN) open_panel(P_SCAN);
    }
}

// ===========================================================================
// Overview: the chain from the antenna to the picture, key numbers, history
void Ui::diag_overview() {
    const float s = scale_;
    const SignalInfo& sig = dt_.sig;
    const bool virt_ts = sig.detail.rfind("virtual: transport", 0) == 0;
    const bool virt_ip = sig.detail.rfind("virtual: ATSC 3.0 IP", 0) == 0;
    const bool no_rf = virt_ts || virt_ip;
    const PlayerState ps = c_.player->state();
    const bool watching = c_.engine->watching();
    // errors in the last ~10 s
    double recent_err = 0;
    for (size_t i = h_err_.v.size() > 20 ? h_err_.v.size() - 20 : 0; i < h_err_.v.size(); i++) recent_err += h_err_.v[i] * 0.5;

    struct Stage {
        std::string name;
        int state;  // 0 not applicable, 1 good, 2 marginal, 3 failed, 4 waiting
        std::string tip;
    };
    std::vector<Stage> st;
    const bool have_level = sig.level_dbfs > -119;
    {
        int lv = !have_level ? 4 : sig.level_dbfs > -6 ? 2 : sig.level_dbfs < -50 ? 2 : 1;
        std::string tip = have_level ? sfmt("Input level %.1f dBFS. About -35 to -10 dBFS is comfortable; near 0 "
                                            "the converter clips, much lower and the gain is too low.",
                                            sig.level_dbfs)
                                     : "No samples yet";
        if (sig.rf <= 0) lv = 0;
        st.push_back({"Antenna input", no_rf ? 0 : lv, no_rf ? "Virtual source: no RF" : tip});
    }
    const int stdn = sig.standard == 1 || dt_.demod == 1 || virt_ts ? 1 : sig.standard == 3 || dt_.demod == 3 || virt_ip ? 3 : 0;
    const int play_state = !watching ? 0 : (!ps.idle && (ps.vw > 0 || !ps.audio_codec.empty())) ? 1 : 4;
    if (stdn == 1) {
        const auto& s1 = dt_.st1;
        const bool d1 = dt_.demod == 1;
        st.push_back({"Pilot", no_rf ? 0 : !d1 ? 4 : s1.pilot_locked ? 1 : 3,
                      sfmt("8-VSB pilot %s, offset %+.0f Hz", s1.pilot_locked ? "found" : "not found", s1.pilot_offset_hz)});
        st.push_back({"Segment sync", no_rf ? 0 : !d1 ? 4 : s1.seg_locked ? 1 : 3,
                      sfmt("%s segment syncs, %s lost", thousands(dt_.a1.segments).c_str(),
                           thousands(dt_.a1.seg_losses).c_str())});
        st.push_back({"Field sync", no_rf ? 0 : !d1 ? 4 : s1.field_locked ? 1 : 3,
                      sfmt("%s fields, %s lost; the equalizer trains on the field syncs",
                           thousands(dt_.a1.fields).c_str(), thousands(dt_.a1.field_losses).c_str())});
        st.push_back({"Error correction", no_rf ? 0 : sig.packets == 0 ? 3 : recent_err > 0 ? 2 : 1,
                      sfmt("Trellis and Reed-Solomon: %s packets, %s corrected, %s uncorrectable (%.0f in the last "
                           "10 s)",
                           thousands(s1.packets).c_str(), thousands(s1.corrected).c_str(),
                           thousands(s1.uncorrectable).c_str(), recent_err)});
        st.push_back({"Transport stream", de_.ts_packets == 0 ? 3 : de_.have_pat ? 1 : 4,
                      sfmt("%s packets at %.2f Mb/s, PAT %s", thousands(de_.ts_packets).c_str(), de_.ts_mbps,
                           de_.have_pat ? "received" : "not yet")});
        st.push_back({"PSIP", de_.have_vct ? 1 : de_.ts_packets ? 4 : 0,
                      sfmt("Virtual channel table %s, %d event tables", de_.have_vct ? "received" : "not yet",
                           de_.eit_tables)});
    } else if (stdn == 3) {
        const auto& s3 = dt_.st3;
        const bool d3 = dt_.demod == 3;
        uint64_t blk = 0, ok = 0;
        for (auto& p : s3.plps) {
            blk += p.blocks;
            ok += p.blocks_ok;
        }
        st.push_back({"Bootstrap", no_rf ? 0 : !d3 ? 4 : s3.bootstrap_found ? 1 : 3,
                      sfmt("%s frames found", thousands(s3.frames).c_str())});
        st.push_back({"L1 signalling", no_rf ? 0 : !d3 ? 4 : dt_.a3.valid ? (s3.l1_fail ? 2 : 1) : 3,
                      sfmt("L1-Basic and L1-Detail: %s frames, %s failed", thousands(s3.frames).c_str(),
                           thousands(s3.l1_fail).c_str())});
        st.push_back({"PLP decoding", no_rf ? 0 : blk == 0 ? (d3 ? 3 : 4) : recent_err > 0 ? 2 : 1,
                      sfmt("LDPC / BCH: %s of %s FEC blocks good (%.0f bad in the last 10 s)", thousands(ok).c_str(),
                           thousands(blk).c_str(), recent_err)});
        {
            // ALP over the baseband packets of every decoded PLP
            uint64_t alp = 0, resync = 0, bbp = 0, comp = 0;
            for (auto& p : dt_.a3.plps) {
                alp += p.link.alp;
                resync += p.link.resync;
                bbp += p.link.bbp;
                comp += p.link.by_type[2];
            }
            const int lstate = ok == 0 ? (d3 ? 3 : 4) : alp == 0 ? 3 : resync * 50 > alp ? 2 : 1;
            st.push_back({"Link layer (ALP)", no_rf ? 0 : lstate,
                          sfmt("%s ALP packets from %s baseband packets; %s resynchronisations to the packet pointer%s",
                               thousands(alp).c_str(), thousands(bbp).c_str(), thousands(resync).c_str(),
                               comp ? sfmt("; %s header-compressed IP packets (ROHC, not decoded)",
                                           thousands(comp).c_str())
                                          .c_str()
                                    : "")});
        }
        st.push_back({"IP packets", de_.ip_packets ? 1 : 3,
                      sfmt("%s packets at %.2f Mb/s in %zu UDP flows", thousands(de_.ip_packets).c_str(), de_.ip_mbps,
                           de_.flows.size())});
        {
            const auto& L = de_.lls;
            std::string tabs;
            for (auto& t : L.tables)
                tabs += sfmt("%s%s%s", tabs.empty() ? "" : ", ", atscrx::a3::lls_table_name(t.id),
                             t.in_signed ? " (signed)" : "");
            const int sl = !de_.services.empty() ? 1 : L.packets ? 2 : de_.ip_packets ? 4 : 0;
            st.push_back({"Service list", sl,
                          !de_.services.empty()
                              ? sfmt("SLT: %zu services in %zu LLS group(s). LLS tables: %s", de_.services.size(),
                                     L.slt_xml.size(), tabs.c_str())
                          : L.packets ? sfmt("%s LLS packets but no usable SLT. Tables: %s%s%s",
                                              thousands(L.packets).c_str(), tabs.empty() ? "none" : tabs.c_str(),
                                              L.last_error.empty() ? "" : ". Last problem: ", L.last_error.c_str())
                                      : "No LLS packets (224.0.23.60:4937) yet"});
        }
        if (watching) {
            const FeedDiag& fd = de_.feed;
            if (de_.have_feed && fd.mmt) {
                const auto& ms = fd.mmt_stats;
                st.push_back({"Service signalling", fd.have_sls ? 1 : ms.packets ? 2 : 4,
                              fd.have_sls ? sfmt("MMT: MPT %s, %zu asset(s)%s",
                                                 ms.package_id.empty() ? "received" : ("package " + ms.package_id).c_str(),
                                                 fd.mmt_assets.size(), fd.mmt_contents.empty() ? "" : ", USBD")
                              : ms.packets ? sfmt("%s MMTP packets, no MPT yet", thousands(ms.packets).c_str())
                                           : "No MMTP packets for this service yet"});
            } else {
                st.push_back({"Service signalling", de_.have_feed && fd.have_sls ? 1 : 4,
                              de_.have_feed ? sfmt("ROUTE: SLS %s, MPD %s", fd.have_sls ? "received" : "not yet",
                                                   fd.have_mpd ? "received" : "not yet")
                                            : "No ATSC 3.0 service selected"});
            }
            int started = 0;
            for (auto& c : fd.comps) started += c.started ? 1 : 0;
            st.push_back({fd.mmt ? "Media (MPUs)" : "Media segments", started ? 1 : 4,
                          sfmt("%d of %zu components receiving", started, fd.comps.size())});
        }
    } else {
        st.push_back({"Demodulator", sig.standard == -1 ? 3 : 4,
                      sig.standard == -1 ? "No ATSC 1.0 pilot and no ATSC 3.0 bootstrap on this RF channel"
                                         : "Looking for ATSC 1.0 or 3.0"});
    }
    if (watching) st.push_back({"Playing", play_state, ps.vw ? sfmt("%s %dx%d", ps.video_codec.c_str(), ps.vw, ps.vh)
                                                              : ps.audio_codec.empty() ? "Waiting for the player"
                                                                                       : "Audio " + ps.audio_codec});

    // the chips, wrapped to the window width
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float pad = 8 * s, dot = 4 * s, h = ImGui::GetTextLineHeight() + 8 * s;
        const float x2 = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        std::vector<float> w(st.size());
        for (size_t i = 0; i < st.size(); i++) w[i] = ImGui::CalcTextSize(st[i].name.c_str()).x + pad * 2 + dot * 3;
        for (size_t i = 0; i < st.size(); i++) {
            const Stage& x = st[i];
            const ImU32 c = x.state == 1 ? kGood : x.state == 2 ? kWarn : x.state == 3 ? kBad : x.state == 4 ? kAccent : kFaint;
            const ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::PushID((int)i);
            ImGui::InvisibleButton("##chip", ImVec2(w[i], h));
            ImGui::PopID();
            dl->AddRectFilled(p, ImVec2(p.x + w[i], p.y + h), (c & 0x00ffffff) | 0x2a000000, 6 * s);
            dl->AddRect(p, ImVec2(p.x + w[i], p.y + h), (c & 0x00ffffff) | 0xa0000000, 6 * s);
            dl->AddCircleFilled(ImVec2(p.x + pad + dot, p.y + h * 0.5f), dot, c);
            dl->AddText(ImVec2(p.x + pad + dot * 3, p.y + 4 * s), x.state == 0 ? kFaint : kText, x.name.c_str());
            if (ImGui::IsItemHovered() && !x.tip.empty()) {
                ImGui::BeginTooltip();
                ImGui::PushTextWrapPos(420 * s);
                ImGui::TextUnformatted(x.tip.c_str());
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }
            if (i + 1 < st.size() && ImGui::GetItemRectMax().x + 4 * s + w[i + 1] < x2) ImGui::SameLine(0, 4 * s);
        }
    }
    note("Green works, yellow is marginal, red failed, blue is waiting. Hover for details.");

    // key numbers
    section(f_body_, "Signal");
    if (ImGui::BeginTable("##keys", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        auto cell = [&](const char* k, const std::string& v, ImU32 col = 0) {
            ImGui::TableNextColumn();
            text_col(kDim, k);
            ImGui::TableNextColumn();
            if (col) text_col(col, v);
            else ImGui::TextUnformatted(v.c_str());
        };
        const bool rx = stdn != 0 && !no_rf;
        cell("SNR", rx ? sfmt("%.1f dB", sig.snr_db) : "-", rx ? (sig.snr_db > (stdn == 1 ? 18 : 12) ? kGood : kWarn) : 0);
        cell("Input level", have_level ? sfmt("%.1f dBFS", sig.level_dbfs) : "-");
        cell("Carrier offset", rx ? sfmt("%+.0f Hz", sig.cfo_hz) : "-");
        cell("Clock offset", rx ? sfmt("%+.2f ppm", sig.ppm) : "-");
        cell(stdn == 3 ? "FEC blocks" : "Packets", thousands(sig.packets));
        cell("Errors", sfmt("%s (%.0f in 10 s)", thousands(sig.errors).c_str(), recent_err),
             recent_err > 0 ? kWarn : 0);
        const double total = (double)sig.packets + (double)sig.errors;
        cell("Error ratio", total > 0 ? sfmt("%.2e", (double)sig.errors / total) : "-");
        cell("Multiplex rate", de_.ts_mbps > 0 || de_.ip_mbps > 0 ? sfmt("%.2f Mb/s", std::max(de_.ts_mbps, de_.ip_mbps)) : "-");
        ImGui::EndTable();
    }
    if (!sig.detail.empty()) note(sig.detail.c_str());
    if (!sig.source.empty()) note(sig.source.c_str());

    // history
    section(f_body_, "Last minutes");
    if (ImGui::BeginTable("##hist", 2, ImGuiTableFlags_SizingStretchSame)) {
        auto hist = [&](const char* id, const char* title, const Series& ser, double lo, double hi, const char* yfmt,
                        ImU32 col, const char* unit) {
            ImGui::TableNextColumn();
            text_col(kDim, title);
            std::vector<float> v(ser.v.begin(), ser.v.end());
            double vmax = hi;
            if (hi <= lo) {  // auto range from the data
                vmax = 0;
                for (float x : v)
                    if (!std::isnan(x)) vmax = std::max(vmax, (double)x);
                vmax = std::max(4.0, vmax * 1.25);
            }
            const double span = std::max(10.0, (double)v.size() * 0.5);
            Plot p = plot_begin(id, 0, 120 * s, -span, 0, lo, vmax, "%.0fs", yfmt, f_small_, s);
            if (v.empty() || std::all_of(v.begin(), v.end(), [](float x) { return std::isnan(x); })) {
                const char* t = "no data";
                const ImVec2 ts = ImGui::CalcTextSize(t);
                p.dl->AddText(ImVec2((p.a.x + p.b.x - ts.x) * 0.5f, (p.a.y + p.b.y - ts.y) * 0.5f), kFaint, t);
            }
            if (v.size() >= 2) plot_series(p, v.data(), (int)v.size(), -(double)(v.size() - 1) * 0.5, 0, col, 1.5f);
            if (p.inside && !v.empty()) {
                const int i = (int)std::lround((double)v.size() - 1 + p.mx() / 0.5);
                if (i >= 0 && i < (int)v.size() && !std::isnan(v[(size_t)i]))
                    ImGui::SetTooltip("%.1f s ago: %.2f %s", -p.mx(), v[(size_t)i], unit);
            }
            plot_end(p);
        };
        hist("##hsnr", "SNR (dB)", h_snr_, 0, 36, nullptr, kAccent, "dB");
        hist("##herr", "Errors per second", h_err_, 0, 0, nullptr, kBad, "per second");
        hist("##hlev", "Input level (dBFS)", h_level_, -70, 0, nullptr, kGood, "dBFS");
        hist("##hrate", "Multiplex rate (Mb/s)", h_rate_, 0, 0, nullptr, kViolet, "Mb/s");
        ImGui::EndTable();
    }

    // channels in the list on this RF channel
    section(f_body_, "This RF channel");
    std::string list;
    for (auto& c : c_.channels->all())
        if (c.rf == sig.rf) list += (list.empty() ? "" : ", ") + c.number() + " " + c.name;
    note(list.empty() ? "No channels in your list on this RF channel." : ("In your list: " + list).c_str());
    if (sig.rf > 0) {
        if (ImGui::Button(sfmt("Rescan RF %d", sig.rf).c_str())) {
            // through the scan window, which also starts a channel again afterwards
            const int rf = sig.rf;
            open_panel(P_SCAN);
            scan_mode_ = 2;
            scan_one_ = rf;
            scan_keep_ = true;
            c_.player->stop();
            live_playing_ = false;
            inspecting_ = false;
            c_.engine->start_scan(std::vector<int>{rf}, true);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Read this RF channel's channel list again (new or renamed subchannels)");
    }
    diag_tuning();
}

// ===========================================================================
// RF: spectrum, waterfall, input statistics, gain
void Ui::diag_rf() {
    const float s = scale_;
    const TunerDiag& d = dt_;
    if (d.spectrum_db.empty()) {
        if (d.sig.virtual_src && (d.sig.detail.rfind("virtual: transport", 0) == 0 ||
                                  d.sig.detail.rfind("virtual: ATSC 3.0 IP", 0) == 0))
            note("This RF channel of the virtual tuner is a recording of demodulated data (a transport stream or "
                 "IP packets), so there are no RF samples to show.");
        else if (d.sig.rf <= 0) note("The tuner is idle.");
        else note("Waiting for samples...");
        diag_tuning();
        return;
    }
    const double fs = d.sample_rate > 0 ? d.sample_rate : 10e6;
    const double fc = d.center_hz / 1e6;
    const double f0 = fc - fs / 2e6, f1 = fc + fs / 2e6;
    const int n = (int)d.spectrum_db.size();
    float lo = FLT_MAX, hi = -FLT_MAX;
    for (float v : d.spectrum_db) {
        lo = std::min(lo, v);
        hi = std::max(hi, v);
    }
    // in-channel power and the noise floor outside the channel
    double in_sum = 0;
    int in_n = 0;
    std::vector<float> outside;
    for (int i = 0; i < n; i++) {
        const double f = f0 + (f1 - f0) * (i + 0.5) / n;
        const double off = std::fabs(f - fc);
        if (off < 2.69) {
            in_sum += std::pow(10.0, d.spectrum_db[(size_t)i] / 10);
            in_n++;
        } else if (off > 3.25 && off < fs / 2e6 - 0.25) {
            outside.push_back(d.spectrum_db[(size_t)i]);
        }
    }
    const double in_mean_db = in_n ? 10 * std::log10(in_sum / in_n) : -200;
    const double ch_power_db = in_n ? 10 * std::log10(in_sum) : -200;
    double floor_db = NAN;
    if (!outside.empty()) {
        std::nth_element(outside.begin(), outside.begin() + (long)outside.size() / 2, outside.end());
        floor_db = outside[outside.size() / 2];
    }

    section(f_body_, "Spectrum");
    const double ylo = std::floor((lo - 4) / 10) * 10, yhi = std::ceil((hi + 4) / 10) * 10;
    Plot p = plot_begin("##spec", 0, 240 * s, f0, f1, ylo, yhi, "%.0f", "%.0f", f_small_, s);
    {
        // the channel and its neighbours
        p.dl->AddRectFilled(p.at(fc - 3, yhi), p.at(fc + 3, ylo), IM_COL32(72, 160, 255, 16));
        plot_vline(p, fc - 3, IM_COL32(72, 160, 255, 150), nullptr, true);
        plot_vline(p, fc + 3, IM_COL32(72, 160, 255, 150), nullptr, true);
        const int rf = d.sig.rf;
        for (int k = -1; k <= 1; k += 2) {
            const int nrf = rf + k;
            if (nrf < 2 || nrf > 69) continue;
            const double nc = rf_center_hz(nrf) / 1e6;
            if (std::fabs(nc - fc) > 6.5) continue;  // not adjacent in frequency (band gaps)
            const ImVec2 q = p.at(std::max(f0, std::min(f1, nc)), yhi);
            const std::string t = sfmt("RF %d", nrf);
            const ImVec2 ts = f_small_->CalcTextSizeA(p.fs, FLT_MAX, 0, t.c_str());
            p.dl->AddText(f_small_, p.fs, ImVec2(std::max(p.a.x + 2, std::min(q.x - ts.x * 0.5f, p.b.x - ts.x - 2)), p.a.y + 2 * s),
                          kFaint, t.c_str());
        }
        const std::string t = sfmt("RF %d", rf);
        const ImVec2 ts = f_small_->CalcTextSizeA(p.fs, FLT_MAX, 0, t.c_str());
        p.dl->AddText(f_small_, p.fs, ImVec2(p.at(fc, yhi).x - ts.x * 0.5f, p.a.y + 2 * s), kAccent, t.c_str());
        if (d.sig.standard == 1 || d.demod == 1) plot_vline(p, fc - 3 + 0.309441, IM_COL32(255, 150, 60, 170), "pilot");
        if (!std::isnan(floor_db)) plot_hline(p, floor_db, IM_COL32(255, 255, 255, 50));
        const double bin = (f1 - f0) / n;
        if (spec_peak_hold_ && (int)spec_peak_.size() == n)
            plot_series(p, spec_peak_.data(), n, f0 + bin / 2, f1 - bin / 2, IM_COL32(255, 150, 60, 170), 1.0f, D_MAX);
        plot_series(p, d.spectrum_db.data(), n, f0 + bin / 2, f1 - bin / 2, kAccent, 1.5f, D_MAX);
        if (p.inside) {
            const int i = std::max(0, std::min(n - 1, (int)((p.mx() - f0) / (f1 - f0) * n)));
            ImGui::SetTooltip("%.3f MHz: %.1f dBFS per %.1f kHz bin", p.mx(), d.spectrum_db[(size_t)i], bin * 1e3);
        }
    }
    plot_end(p);
    const float px0 = p.a.x, px1 = p.b.x;
    if (ImGui::Checkbox("Peak hold", &spec_peak_hold_)) spec_peak_.clear();
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset peaks")) spec_peak_.clear();
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    legend("this channel", IM_COL32(72, 160, 255, 150));
    ImGui::SameLine();
    legend("noise floor", IM_COL32(255, 255, 255, 90));
    ImGui::SameLine();
    note("frequency in MHz, power in dBFS");

    section(f_body_, "Waterfall (seconds ago, newest at the top)");
    waterfall_draw(px0, px1, 170 * s);
    ImGui::Checkbox("Automatic levels", &wf_auto_);
    if (!wf_auto_) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(220 * s);
        ImGui::DragFloatRange2("##wfr", &wf_lo_, &wf_hi_, 0.5f, -160, 0, "low %.0f dB", "high %.0f dB");
    } else {
        ImGui::SameLine();
        text_col(kDim, sfmt("%.0f to %.0f dBFS", wf_lo_, wf_hi_));
    }

    section(f_body_, "Input");
    // level meter: -70..0 dBFS with the comfortable range marked
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 o = ImGui::GetCursorScreenPos();
        const float W = ImGui::GetContentRegionAvail().x, H = 16 * s;
        ImGui::Dummy(ImVec2(W, H + fpx(f_small_) + 4 * s));
        auto X = [&](double db) { return o.x + (float)((std::max(-70.0, std::min(0.0, db)) + 70) / 70) * W; };
        dl->AddRectFilled(o, ImVec2(o.x + W, o.y + H), IM_COL32(20, 24, 32, 255), 3 * s);
        dl->AddRectFilled(ImVec2(X(-35), o.y), ImVec2(X(-10), o.y + H), IM_COL32(90, 205, 125, 50));
        dl->AddRectFilled(ImVec2(X(-6), o.y), ImVec2(X(0), o.y + H), IM_COL32(230, 80, 80, 60));
        const double lvl = d.rms_dbfs;
        const ImU32 c = lvl > -6 ? kBad : lvl < -50 ? kWarn : kGood;
        dl->AddRectFilled(o, ImVec2(X(lvl), o.y + H), (c & 0x00ffffff) | 0xb0000000, 3 * s);
        const double pk = d.peak > 0 ? 20 * std::log10(d.peak) : -100;
        dl->AddLine(ImVec2(X(pk), o.y - 2 * s), ImVec2(X(pk), o.y + H + 2 * s), kText, 2 * s);
        for (int db = -70; db <= 0; db += 10) {
            const std::string t = sfmt("%d", db);
            dl->AddText(f_small_, fpx(f_small_), ImVec2(X(db) - (db == 0 ? 12 * s : 0), o.y + H + 2 * s), kFaint, t.c_str());
        }
    }
    if (kv_begin("##iq", 230 * s)) {
        kv("Input level (RMS)", sfmt("%.1f dBFS", d.rms_dbfs),
           d.rms_dbfs > -6 ? kBad : d.rms_dbfs < -50 ? kWarn : 0);
        kv("Peak sample", d.peak > 0 ? sfmt("%.1f dBFS (white line)", 20 * std::log10(d.peak)) : "-");
        kv("Clipping", sfmt("%.3f %% of samples at full scale", d.clip_pct), d.clip_pct > 0.01 ? kBad : 0);
        kv("DC offset", sfmt("I %+.2f %%, Q %+.2f %% of full scale", d.dc_i * 100, d.dc_q * 100));
        kv("Channel power", in_n ? sfmt("%.1f dBFS (within +/-2.69 MHz)", ch_power_db) : "-");
        if (!std::isnan(floor_db) && in_n) {
            kv("Noise floor outside", sfmt("%.1f dBFS per bin", floor_db));
            kv("Channel above the floor", sfmt("%.1f dB (rough: assumes quiet neighbours)", in_mean_db - floor_db));
        }
        kv("Sample rate", sfmt("%.3f MS/s", fs / 1e6));
        kv("Tuned to", sfmt("%.3f MHz (RF %d)", fc, d.sig.rf));
        kv("Gain", d.gains);
        if (!d.sig.source.empty()) kv("Device", d.sig.source);
        ImGui::EndTable();
    }
    if (d.rms_dbfs > -6) text_col(kBad, "Near clipping: lower the gain.");
    else if (d.rms_dbfs < -50 && !d.sig.virtual_src) text_col(kWarn, "Low input: raise the gain.");

    if (!c_.virtual_tuner) {
        section(f_body_, "Gain");
        Settings& st = *c_.settings;
        bool ch = false;
        static const char* modes[] = {"Linearity preset", "Sensitivity preset", "Manual"};
        ImGui::SetNextItemWidth(240 * s);
        ch |= ImGui::Combo("Mode", &st.gain_mode, modes, 3);
        if (st.gain_mode < 2) {
            ImGui::SetNextItemWidth(320 * s);
            ch |= ImGui::SliderInt("Gain##g", &st.gain, 0, 21);
        } else {
            ImGui::SetNextItemWidth(320 * s);
            ch |= ImGui::SliderInt("LNA", &st.lna, 0, 14);
            ImGui::SetNextItemWidth(320 * s);
            ch |= ImGui::SliderInt("Mixer", &st.mixer, 0, 15);
            ImGui::SetNextItemWidth(320 * s);
            ch |= ImGui::SliderInt("VGA", &st.vga, 0, 15);
        }
        if (ch) {
            c_.engine->apply_gains();
            st.save();
        }
        note("Changes apply at once and are saved. The linearity presets cope better with strong nearby "
             "stations; the sensitivity presets add gain early for weak ones.");
    }
    section(f_body_, "Tuning");
    diag_tuning();
}

// ===========================================================================
// Demodulator
void Ui::diag_demod() {
    const TunerDiag& d = dt_;
    if (d.demod == 1 && d.a1.valid) diag_demod_a1();
    else if (d.demod == 3) diag_demod_a3();
    else if (d.sig.detail.rfind("virtual: transport", 0) == 0)
        note("This RF channel of the virtual tuner replays a transport stream: there is no demodulator.");
    else if (d.sig.detail.rfind("virtual: ATSC 3.0 IP", 0) == 0)
        note("This RF channel of the virtual tuner replays ATSC 3.0 IP packets: there is no demodulator.");
    else if (d.sig.standard == -1) note("No ATSC 1.0 pilot and no ATSC 3.0 bootstrap on this RF channel.");
    else if (d.sig.rf <= 0) note("The tuner is idle.");
    else note("Waiting for the demodulator...");
}

void Ui::diag_demod_a1() {
    const float s = scale_;
    const atscrx::Atsc1Diag& a = dt_.a1;
    const atscrx::Atsc1Status& st = dt_.st1;
    section(f_body_, "8-VSB receiver");
    if (kv_begin("##a1", 260 * s)) {
        auto yesno = [](bool b) { return std::string(b ? "locked" : "not locked"); };
        kv("Pilot", yesno(st.pilot_locked) + sfmt(", offset %+.0f Hz", st.pilot_offset_hz), st.pilot_locked ? kGood : kBad);
        kv("Segment sync", yesno(st.seg_locked), st.seg_locked ? kGood : kBad);
        kv("Field sync", yesno(st.field_locked), st.field_locked ? kGood : kBad);
        kv("SNR (equalizer output)", sfmt("%.1f dB", st.snr_db));
        kv("Mean square error", sfmt("%.3f on field syncs, %.3f on data (%.1f dB)", a.mse_train, a.mse_dd,
                                     a.mse_dd > 0 ? 10 * std::log10(21.0 / a.mse_dd) : 0.0));
        kv("Symbol clock", sfmt("%+.2f ppm", st.symbol_rate_ppm));
        kv("Pilot level", sfmt("%.1f dB below the signal (nominal about 11 dB)", -a.pilot_db));
        kv("Pilot DC after AGC", sfmt("%.3f (nominal 1.25)", a.dc));
        kv("Segments / fields", sfmt("%s / %s", thousands(a.segments).c_str(), thousands(a.fields).c_str()));
        kv("Sync losses", sfmt("%s segment, %s field", thousands(a.seg_losses).c_str(), thousands(a.field_losses).c_str()),
           a.field_losses ? kWarn : 0);
        const double pk = (double)st.packets + (double)st.uncorrectable;
        kv("Reed-Solomon", sfmt("%s packets, %s corrected, %s uncorrectable", thousands(st.packets).c_str(),
                                thousands(st.corrected).c_str(), thousands(st.uncorrectable).c_str()),
           st.uncorrectable ? kWarn : 0);
        kv("Packet error ratio", pk > 0 ? sfmt("%.2e", (double)st.uncorrectable / pk) : "-");
        ImGui::EndTable();
    }

    // equalizer taps as an echo profile
    section(f_body_, "Echo profile (equalizer taps)");
    if (a.ffe.empty()) {
        note("The equalizer has not started.");
        return;
    }
    const double T = 1e6 / 10.762238e6;  // symbol period in microseconds
    const float main = std::max(1e-6f, std::fabs(a.ffe[(size_t)a.ffe_main]));
    struct Tap {
        double us, db;
        int kind;  // 0 feed-forward, 1 decision feedback
    };
    std::vector<Tap> taps;
    for (size_t k = 0; k < a.ffe.size(); k++)
        taps.push_back({((double)a.ffe_main - (double)k) * T, 20 * std::log10(std::max(1e-6f, std::fabs(a.ffe[k])) / main), 0});
    for (size_t k = 0; k < a.dfe.size(); k++)
        taps.push_back({(double)(a.dfe.size() - k) * T, 20 * std::log10(std::max(1e-6f, std::fabs(a.dfe[k])) / main), 1});
    const double xmin = -((double)a.ffe.size() - 1 - a.ffe_main) * T - 0.3, xmax = (double)a.dfe.size() * T + 0.3;
    Plot p = plot_begin("##echo", 0, 210 * s, xmin, xmax, -50, 3, "%.0f", "%.0f", f_small_, s);
    plot_vline(p, 0, IM_COL32(255, 255, 255, 60));
    for (auto& t : taps) {
        const ImU32 c = t.kind ? kOrange : kAccent;
        const double y = std::max(-50.0, t.db);
        const ImVec2 q0 = p.at(t.us, -50), q1 = p.at(t.us, y);
        p.dl->AddLine(q0, q1, (c & 0x00ffffff) | 0x90000000, 1.5f * s);
        if (t.db > -45) p.dl->AddCircleFilled(q1, 2.2f * s, c);
    }
    if (p.inside) {
        const Tap* best = nullptr;
        for (auto& t : taps)
            if (!best || std::fabs(t.us - p.mx()) < std::fabs(best->us - p.mx())) best = &t;
        if (best)
            ImGui::SetTooltip("%s tap at %+.2f us (%+.0f symbols, path %+.0f m): %.1f dB",
                              best->kind ? "Feedback" : "Feed-forward", best->us, best->us / T, best->us * 299.79,
                              best->db);
    }
    plot_end(p);
    legend("feed-forward taps (left of 0: arrives before the main path)", kAccent);
    ImGui::SameLine();
    legend("decision feedback taps", kOrange);
    note("Delay after the strongest path in microseconds, level relative to it in dB. Each microsecond is about "
         "300 m of extra path.");
    // strongest echoes
    // one entry per echo: taps that are local peaks along the delay axis,
    // away from the main path's own shoulders (pulse shape and timing)
    std::vector<Tap> cand;
    for (int kind = 0; kind < 2; kind++) {
        std::vector<Tap> seq;
        for (auto& t : taps)
            if (t.kind == kind) seq.push_back(t);
        std::sort(seq.begin(), seq.end(), [](const Tap& x, const Tap& y) { return x.us < y.us; });
        for (size_t i = 0; i < seq.size(); i++) {
            const Tap& t = seq[i];
            if (std::fabs(t.us) < T * 3.5 || t.db < -32) continue;
            bool peak = true;
            for (size_t j = i > 2 ? i - 2 : 0; j <= i + 2 && j < seq.size(); j++)
                if (j != i && seq[j].db > t.db) peak = false;
            if (peak) cand.push_back(t);
        }
    }
    std::sort(cand.begin(), cand.end(), [](const Tap& x, const Tap& y) { return x.db > y.db; });
    std::vector<Tap> echoes;
    for (auto& c : cand) {
        bool near = false;
        for (auto& e : echoes) near = near || std::fabs(e.us - c.us) < 0.35;
        if (!near) echoes.push_back(c);
        if (echoes.size() >= 6) break;
    }
    if (!echoes.empty() && ImGui::BeginTable("##echoes", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Strongest echoes");
        ImGui::TableSetupColumn("Delay");
        ImGui::TableSetupColumn("Extra path");
        ImGui::TableSetupColumn("Level");
        ImGui::TableHeadersRow();
        for (auto& e : echoes) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(e.us < 0 ? "pre-echo" : e.kind ? "post-echo (feedback)" : "post-echo (feed-forward)");
            ImGui::TableNextColumn();
            ImGui::Text("%+.2f us", e.us);
            ImGui::TableNextColumn();
            ImGui::Text("%+.0f m", e.us * 299.79);
            ImGui::TableNextColumn();
            text_col(e.db > -12 ? kWarn : kText, sfmt("%.1f dB", e.db));
        }
        ImGui::EndTable();
    }

    // symbols after the equalizer
    if (!a.symbols.empty()) {
        section(f_body_, "Symbols after the equalizer");
        if (ImGui::BeginTable("##sym", 2, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextColumn();
            text_col(kDim, "Histogram (the 8 levels -7 .. +7)");
            const int NB = 240;
            std::vector<float> h(NB, 0.f);
            for (float v : a.symbols) {
                const int i = (int)((v + 10) / 20 * NB);
                if (i >= 0 && i < NB) h[(size_t)i] += 1;
            }
            const float hm = std::max(1.f, *std::max_element(h.begin(), h.end()));
            Plot q = plot_begin("##shist", 0, 160 * s, -10, 10, 0, 1.08, "%.0f", nullptr, f_small_, s);
            for (int lv = -7; lv <= 7; lv += 2) plot_vline(q, lv, IM_COL32(255, 255, 255, 40));
            for (int i = 0; i < NB; i++) {
                if (h[(size_t)i] <= 0) continue;
                const double x0 = -10 + 20.0 * i / NB, x1 = -10 + 20.0 * (i + 1) / NB;
                q.dl->AddRectFilled(q.at(x0, h[(size_t)i] / hm), q.at(x1, 0), kAccent);
            }
            plot_end(q);
            ImGui::TableNextColumn();
            text_col(kDim, "Recent symbols (slicer view)");
            const int N = (int)a.symbols.size();
            Plot r = plot_begin("##sscat", 0, 160 * s, 0, N, -10, 10, "%.0f", "%.0f", f_small_, s);
            for (int lv = -7; lv <= 7; lv += 2) plot_hline(r, lv, IM_COL32(255, 255, 255, 40));
            const float dsz = 1.0f * s;
            for (int i = 0; i < N; i++) {
                const ImVec2 c = r.at(i, a.symbols[(size_t)i]);
                r.dl->AddRectFilled(ImVec2(c.x - dsz, c.y - dsz), ImVec2(c.x + dsz, c.y + dsz), IM_COL32(110, 190, 255, 90));
            }
            plot_end(r);
            ImGui::EndTable();
        }
        note("Clean reception shows eight narrow peaks. Noise widens them; when neighbouring peaks merge, the "
             "trellis decoder starts making errors.");
    }
}

void Ui::diag_demod_a3() {
    const float s = scale_;
    const atscrx::Atsc3Diag& a = dt_.a3;
    const atscrx::Atsc3Status& st = dt_.st3;
    namespace a3 = atscrx::a3;
    section(f_body_, "OFDM receiver");
    if (kv_begin("##a3", 260 * s)) {
        kv("Frames", sfmt("%s (%.2f per second)", thousands(st.frames).c_str(), a.frame_rate));
        kv("L1 failures", thousands(st.l1_fail), st.l1_fail ? kWarn : 0);
        kv("SNR (pilots)", sfmt("%.1f dB", st.snr_db));
        kv("Carrier offset", sfmt("%+.0f Hz", st.cfo_hz));
        kv("Sample clock", sfmt("%+.2f ppm", st.clock_ppm));
        ImGui::EndTable();
    }
    if (!a.valid) {
        note(st.bootstrap_found ? "Bootstrap found; waiting for L1 signalling..." : "Looking for the bootstrap...");
        return;
    }
    const double rate = a.baseband_rate > 0 ? a.baseband_rate : 6.912e6;

    // PLPs
    section(f_body_, "Physical layer pipes");
    if (ImGui::BeginTable("##plps", 10, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollX,
                          ImVec2(0, table_h(a.plps.size())))) {
        const char* cols[] = {"PLP", "Modulation", "FEC", "Interleaver", "Cells", "FEC blocks", "Bad", "Iter.", "MER", "Rate"};
        for (auto c : cols) ImGui::TableSetupColumn(c);
        ImGui::TableHeadersRow();
        for (auto& p : a.plps) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text("%d%s%s", p.id, p.lls ? " LLS" : "",
                        p.layer ? " (LDM enh.)" : p.ldm_enh >= 0 ? " (LDM core)" : "");
            if (ImGui::IsItemHovered()) {
                if (p.unsupported) ImGui::SetTooltip("Not decoded: %s", p.note.c_str());
                else if (p.layer)
                    ImGui::SetTooltip("LDM enhanced layer %.1f dB below core PLP %d. Decoded from the cells left after "
                                      "cancelling the core: %s cells with decoded core decisions, %s with sliced ones.",
                                      p.ldm_db, p.ldm_core, thousands(p.ldm_cancelled).c_str(),
                                      thousands(p.ldm_sliced).c_str());
                else if (p.ldm_enh >= 0)
                    ImGui::SetTooltip("LDM core layer: decoded with enhanced PLP %d (%.1f dB below) as interference; "
                                      "the constellation shows the combined cells.",
                                      p.ldm_enh, p.ldm_db);
            }
            ImGui::TableNextColumn();
            ImGui::Text("%s %s", a3::mod_name(p.mod), a3::rate_name(p.cod));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(fec_name(p.fec_type));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(ti_name(p.ti_mode));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(thousands((uint64_t)p.size).c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(thousands(p.blocks).c_str());
            ImGui::TableNextColumn();
            const uint64_t bad = p.blocks - p.blocks_ok;
            text_col(bad ? kWarn : kFaint, thousands(bad));
            if (ImGui::IsItemHovered() && p.blocks)
                ImGui::SetTooltip("Block error ratio %.2e", (double)bad / (double)p.blocks);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(p.blocks ? sfmt("%.1f", (double)p.iters / p.blocks).c_str() : "-");
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(p.mer_db > 0 ? sfmt("%.1f dB", p.mer_db).c_str() : "-");
            ImGui::TableNextColumn();
            auto it = plp_mbps_.find(p.id);
            ImGui::TextUnformatted(it != plp_mbps_.end() ? sfmt("%.2f Mb/s", it->second).c_str() : "-");
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Payload decoded per second. BCH corrected %s bits; %s IP and %s TS packets.",
                                  thousands(p.bch_fixed).c_str(), thousands(p.ip).c_str(), thousands(p.ts).c_str());
        }
        ImGui::EndTable();
    }
    note("MER: equalized cells against the nearest constellation point. Iter.: average LDPC decoder iterations "
         "per block (more means the code works harder). Rate: payload decoded per second.");

    // link layer: baseband packets -> ALP
    bool any_link = false;
    for (auto& p : a.plps) any_link |= p.link.bbp > 0;
    if (any_link) {
        section(f_body_, "Link layer (baseband packets and ALP)");
        if (ImGui::BeginTable("##alp", 9, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollX,
                              ImVec2(0, table_h(a.plps.size())))) {
            const char* cols[] = {"PLP",  "BB packets", "Bad", "Ext. bytes", "ALP packets",
                                  "IPv4", "Other types", "Concat/seg", "Resyncs"};
            for (auto c : cols) ImGui::TableSetupColumn(c);
            ImGui::TableHeadersRow();
            for (auto& p : a.plps) {
                if (p.unsupported) continue;
                const auto& L = p.link;
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%d", p.id);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(thousands(L.bbp).c_str());
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s carry no ALP packet start (pointer 8191)", thousands(L.no_start).c_str());
                ImGui::TableNextColumn();
                text_col(L.bbp_bad ? kWarn : kFaint, thousands(L.bbp_bad));
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(human_size(L.ext_bytes).c_str());
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s baseband packets with a header extension (padding or counter)",
                                      thousands(L.bbp_ext).c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(thousands(L.alp).c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(thousands(L.by_type[0]).c_str());
                ImGui::TableNextColumn();
                std::string ot;
                static const char* tn[8] = {"IPv4", "res.1", "compressed IP", "res.3", "signalling", "res.5", "ext.", "TS"};
                for (int t = 1; t < 8; t++)
                    if (L.by_type[t]) ot += sfmt("%s%s %s", ot.empty() ? "" : ", ", thousands(L.by_type[t]).c_str(), tn[t]);
                text_col(L.by_type[2] ? kWarn : ot.empty() ? kFaint : kText, ot.empty() ? "-" : ot);
                if (ImGui::IsItemHovered() && L.by_type[2])
                    ImGui::SetTooltip("Header-compressed IP (ROHC-U) is not decoded by this receiver");
                ImGui::TableNextColumn();
                ImGui::Text("%s / %s", thousands(L.concat).c_str(), thousands(L.segments).c_str());
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Concatenated ALP packets / segments (%s reassemblies lost). Sub-stream IDs %s, "
                                      "header extensions %s.",
                                      thousands(L.seg_lost).c_str(), thousands(L.sid).c_str(),
                                      thousands(L.hdr_ext).c_str());
                ImGui::TableNextColumn();
                text_col(L.resync ? kWarn : kFaint, thousands(L.resync));
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Times a packet boundary disagreed with the baseband packet pointer and the "
                                      "parser jumped to it. Occasional after bad blocks is normal; steady growth "
                                      "on good blocks means a format this receiver misreads.");
            }
            ImGui::EndTable();
        }
        for (auto& p : a.plps) {
            if (p.lmt.empty()) continue;
            if (ImGui::TreeNode(sfmt("Link mapping table (PLP %d, version %d, %zu entries)##lmt%d", p.id,
                                     p.lmt_version, p.lmt.size(), p.id)
                                    .c_str())) {
                if (ImGui::BeginTable("##lmtt", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
                    for (auto c : {"PLP", "Source", "Destination", "Flags"}) ImGui::TableSetupColumn(c);
                    ImGui::TableHeadersRow();
                    for (auto& m : p.lmt) {
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        ImGui::Text("%d", m.plp);
                        ImGui::TableNextColumn();
                        ImGui::Text("%s:%d", ip_text(m.src).c_str(), m.sport);
                        ImGui::TableNextColumn();
                        ImGui::Text("%s:%d", ip_text(m.dst).c_str(), m.dport);
                        ImGui::TableNextColumn();
                        std::string fl;
                        if (m.sid >= 0) fl += sfmt("SID %d ", m.sid);
                        if (m.context >= 0) fl += sfmt("ROHC context %d", m.context);
                        ImGui::TextUnformatted(fl.c_str());
                    }
                    ImGui::EndTable();
                }
                ImGui::TreePop();
            }
        }
    }

    // constellation
    if (!a.plps.empty()) {
        section(f_body_, "Constellation");
        if (plp_sel_ >= (int)a.plps.size()) plp_sel_ = 0;
        for (size_t i = 0; i < a.plps.size(); i++) {
            if (i) ImGui::SameLine();
            ImGui::RadioButton(sfmt("PLP %d##cs%zu", a.plps[i].id, i).c_str(), &plp_sel_, (int)i);
        }
        const auto& pl = a.plps[(size_t)plp_sel_];
        float R = 1.0f;
        for (auto& c : pl.ideal) R = std::max(R, std::abs(c));
        R *= 1.3f;
        const float side = std::min(ImGui::GetContentRegionAvail().x, 340 * s);
        ImGui::BeginGroup();
        Plot p = plot_begin("##cons", side, side, -R, R, -R, R, "%.1f", "%.1f", f_small_, s);
        plot_vline(p, 0, IM_COL32(255, 255, 255, 30));
        plot_hline(p, 0, IM_COL32(255, 255, 255, 30));
        const float dsz = std::max(0.8f, 1.0f * s);
        const ImU32 dc = pl.cells.size() > 3000 ? IM_COL32(110, 190, 255, 70) : IM_COL32(110, 190, 255, 130);
        for (auto& c : pl.cells) {
            const ImVec2 q = p.at(c.real(), c.imag());
            p.dl->AddRectFilled(ImVec2(q.x - dsz, q.y - dsz), ImVec2(q.x + dsz, q.y + dsz), dc);
        }
        for (auto& c : pl.ideal) {
            const ImVec2 q = p.at(c.real(), c.imag());
            const float k = 2.5f * s;
            p.dl->AddLine(ImVec2(q.x - k, q.y), ImVec2(q.x + k, q.y), IM_COL32(255, 150, 60, 200));
            p.dl->AddLine(ImVec2(q.x, q.y - k), ImVec2(q.x, q.y + k), IM_COL32(255, 150, 60, 200));
        }
        plot_end(p);
        ImGui::EndGroup();
        ImGui::SameLine();
        ImGui::BeginGroup();
        ImGui::Text("PLP %d: %s, code rate %s", pl.id, a3::mod_name(pl.mod), a3::rate_name(pl.cod));
        ImGui::Text("MER %.1f dB", pl.mer_db);
        ImGui::Text("%zu cells shown", pl.cells.size());
        text_col(kDim, "Orange crosses: the ideal points");
        text_col(kDim, "(non-uniform constellation");
        text_col(kDim, "for this code rate)");
        ImGui::EndGroup();
    }

    // channel
    if (!a.chan_db.empty()) {
        section(f_body_, "Channel frequency response");
        const int n = (int)a.chan_db.size();
        const double span = a.chan_carriers * a.carrier_spacing_hz / 1e6;
        // relative to the median, so a flat channel sits on 0 dB
        std::vector<float> rel(a.chan_db);
        std::nth_element(rel.begin(), rel.begin() + n / 2, rel.end());
        const float med = rel[(size_t)n / 2];
        float hi = -FLT_MAX, lo = FLT_MAX;
        for (int i = 0; i < n; i++) {
            rel[(size_t)i] = a.chan_db[(size_t)i] - med;
            hi = std::max(hi, rel[(size_t)i]);
            lo = std::min(lo, rel[(size_t)i]);
        }
        const double yhi = std::max(6.0, std::ceil((hi + 2.0) / 3.0) * 3.0);
        const double ylo = std::min(-12.0, std::floor((lo - 2.0) / 6.0) * 6.0);
        Plot p = plot_begin("##chan", 0, 170 * s, -span / 2, span / 2, ylo, yhi, "%.1f", "%.0f", f_small_, s);
        plot_hline(p, 0, IM_COL32(255, 255, 255, 50));
        plot_series(p, rel.data(), n, -span / 2, span / 2, kGood, 1.5f, D_MEAN);
        if (p.inside) {
            const int i = std::max(0, std::min(n - 1, (int)((p.mx() + span / 2) / span * n)));
            ImGui::SetTooltip("%+.3f MHz: %+.1f dB", p.mx(), rel[(size_t)i]);
        }
        plot_end(p);
        note("Channel estimate across the occupied band (MHz from the centre), relative to its median. Flat is "
             "good; ripple and notches come from echoes.");
    }
    if (!a.delay_db.empty()) {
        section(f_body_, "Delay profile");
        const int n = (int)a.delay_db.size();
        const double t0 = a.delay_t0_us, t1 = a.delay_t0_us + a.delay_dt_us * (n - 1);
        const double tx = std::max(t1, a.guard_us * 1.08);  // keep the guard interval in view
        Plot p = plot_begin("##delay", 0, 170 * s, t0, tx, -50, 3, "%.0f", "%.0f", f_small_, s);
        plot_vline(p, 0, IM_COL32(255, 255, 255, 60));
        if (a.guard_us > 0) plot_vline(p, a.guard_us, IM_COL32(255, 150, 60, 190), "guard interval", true);
        plot_series(p, a.delay_db.data(), n, t0, t1, kViolet, 1.5f, D_MAX);
        if (p.inside) {
            const int i = std::max(0, std::min(n - 1, (int)std::lround((p.mx() - t0) / a.delay_dt_us)));
            ImGui::SetTooltip("%+.2f us (path %+.0f m): %.1f dB", p.mx(), p.mx() * 299.79, a.delay_db[(size_t)i]);
        }
        plot_end(p);
        note("Impulse response of the channel: echo delays in microseconds after the strongest path (Hann "
             "window, so the main path has small skirts of its own). Echoes beyond the guard interval (orange) "
             "cause interference between symbols.");
    }

    // signalling
    section(f_body_, "Bootstrap");
    if (kv_begin("##bs", 260 * s)) {
        kv("Version", sfmt("major 0, minor %d", a.bs_minor));
        kv("Emergency alert wake-up", a.bs_ea_wake ? sfmt("set (%d)", a.bs_ea_wake) : "not set", a.bs_ea_wake ? kWarn : 0);
        kv("System bandwidth", bw_name(a.bs_bw));
        kv("Sample rate", sfmt("%.3f MHz (coefficient %d)", rate / 1e6, a.bs_bsr));
        kv("Time to the next frame", "at least " + mttn_text(a.bs_mttn));
        kv("Preamble structure", sfmt("%d: %s FFT, guard %d samples (%.1f us), pilot spacing Dx %d, L1-Basic mode %d",
                                      a.bs_ps, fft_name(a.pre_fft), a3::gi_samples(a.pre_gi), gi_us(a.pre_gi, rate),
                                      a.pre_dx, a.pre_l1b_mode));
        kv("Correlation quality", sfmt("%.2f", a.bs_quality));
        ImGui::EndTable();
    }
    const a3::L1Basic& b = a.l1b;
    section(f_body_, "L1-Basic");
    if (kv_begin("##l1b", 260 * s)) {
        kv("Version", sfmt("%d", b.version));
        kv("Frame length mode",
           b.flm ? sfmt("symbol aligned (time offset %d, additional samples %d)", b.time_offset, b.additional_samples)
                 : sfmt("time aligned, %d ms, %d excess samples", b.frame_length * 5, b.excess_samples));
        kv("Subframes", sfmt("%d", b.num_subframes + 1));
        kv("Preamble", sfmt("%d symbols, carrier reduction %d", b.preamble_num_symbols + 1, b.preamble_cred));
        kv("LLS in this frame", b.lls_flag ? "yes" : "no");
        kv("Time information", b.time_info_flag == 0 ? "none"
                               : b.time_info_flag == 1 ? "milliseconds"
                               : b.time_info_flag == 2 ? "microseconds" : "nanoseconds");
        kv("Return channel", b.return_channel ? "yes" : "no");
        kv("PAPR reduction", papr_name(b.papr));
        bool mimo = b.sf_mimo != 0;
        for (auto& f : a.l1d.subframes) mimo = mimo || f.mimo;
        kv("MIMO pilot encoding", !mimo ? "not used (no MIMO subframes)" : b.mimo_sp_enc ? "null pilot" : "Walsh-Hadamard");
        kv("L1-Detail", sfmt("%d bytes, FEC mode %d, additional parity %d, %d cells, content tag %d", b.l1d_size_bytes,
                             b.l1d_fec_type + 1, b.l1d_apm, b.l1d_total_cells, b.l1d_content_tag));
        kv("First subframe", sfmt("%s FFT, guard %d (%d samples), SP%d_%d boost %d, %d symbols, carrier reduction %d, "
                                  "MIMO %s, MISO %s, SBS %s/%s",
                                  fft_name(b.sf_fft), b.sf_gi, a3::gi_samples(b.sf_gi), a3::sp_dx(b.sf_sp),
                                  a3::sp_dy(b.sf_sp), b.sf_spb, b.sf_nsyms + 1, b.sf_cred, b.sf_mimo ? "on" : "off",
                                  miso_name(b.sf_miso), b.sf_sbs_first ? "yes" : "no", b.sf_sbs_last ? "yes" : "no"));
        ImGui::EndTable();
    }
    const a3::L1Detail& l = a.l1d;
    section(f_body_, "L1-Detail");
    if (kv_begin("##l1d", 260 * s)) {
        kv("Version", sfmt("%d", l.version));
        kv("Channel bonding", l.num_rf ? sfmt("with %d other RF channel(s)", l.num_rf) : "none");
        if (l.version >= 1) kv("Broadcast stream ID", sfmt("0x%04x (%d)", l.bsid, l.bsid));
        if (b.time_info_flag) {
            const time_t t = (time_t)l.time_sec - 37;  // PTP (TAI) to UTC, 37 leap seconds
            struct tm g;
            gmtime_r(&t, &g);
            char tb[48];
            strftime(tb, sizeof tb, "%Y-%m-%d %H:%M:%S", &g);
            kv("Time (UTC)", sfmt("%s.%03d (PTP %u s)", tb, l.time_msec, l.time_sec));
        }
        ImGui::EndTable();
    }
    if (!l.subframes.empty() &&
        ImGui::BeginTable("##sf", 9, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollX,
                          ImVec2(0, table_h(l.subframes.size())))) {
        const char* cols[] = {"Subframe", "FFT", "Guard", "Pilots", "Symbols", "Carriers", "Freq. interl.", "SBS",
                              "PLPs"};
        for (auto c : cols) ImGui::TableSetupColumn(c);
        ImGui::TableHeadersRow();
        for (size_t i = 0; i < l.subframes.size(); i++) {
            const auto& f = l.subframes[i];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text("%zu%s", i, f.mimo ? " MIMO" : "");
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(fft_name(f.fft));
            ImGui::TableNextColumn();
            ImGui::Text("GI%d %d (%.1f us)", f.gi, a3::gi_samples(f.gi), gi_us(f.gi, rate));
            ImGui::TableNextColumn();
            ImGui::Text("SP%d_%d boost %d", a3::sp_dx(f.sp), a3::sp_dy(f.sp), f.spb);
            ImGui::TableNextColumn();
            ImGui::Text("%d", f.nsyms + 1);
            ImGui::TableNextColumn();
            ImGui::Text("%d (Cred %d)", a3::num_carriers(f.fft, f.cred), f.cred);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(f.freq_interleaver ? "on" : "off");
            ImGui::TableNextColumn();
            ImGui::Text("%s/%s", f.sbs_first ? "first" : "-", f.sbs_last ? "last" : "-");
            ImGui::TableNextColumn();
            std::string pl;
            for (auto& x : f.plps) pl += (pl.empty() ? "" : ", ") + std::to_string(x.id);
            ImGui::TextUnformatted(pl.c_str());
        }
        ImGui::EndTable();
    }
    if (!a.l1_text.empty() && ImGui::CollapsingHeader("L1 summary as text")) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted(a.l1_text.c_str());
        ImGui::PopTextWrapPos();
    }
}

// ===========================================================================
// Stream: transport stream PIDs and PSIP, or IP flows, services and ROUTE
void Ui::diag_stream() {
    const float s = scale_;
    const EngineDiag& e = de_;
    const ImGuiTableFlags tf = ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_Resizable |
                               ImGuiTableFlags_BordersInnerV;
    if (e.rf <= 0) {
        note("The tuner is idle.");
        return;
    }
    if (e.ts_packets == 0 && e.ip_packets == 0) {
        note(dt_.sig.standard == -1 ? "Nothing received on this RF channel." : "No data from the demodulator yet.");
        return;
    }
    if (e.ts_packets > 0) {
        section(f_body_, "Transport stream");
        std::string sum = sfmt("%.2f Mb/s, %s packets, %zu PIDs", e.ts_mbps, thousands(e.ts_packets).c_str(), e.pids.size());
        if (e.tsid >= 0) sum += sfmt(", TSID 0x%04x (%d)", e.tsid, e.tsid);
        ImGui::TextUnformatted(sum.c_str());
        std::string t2 = std::string("PAT ") + (e.have_pat ? "yes" : "no") + ", VCT " + (e.have_vct ? "yes" : "no") +
                         sfmt(", %d event tables", e.eit_tables);
        if (e.stt > 0) {
            const double diff = (double)e.stt - (double)now_unix();
            const std::string off = std::fabs(diff) < 120 ? sfmt("%+.0f s", diff)
                                    : std::fabs(diff) < 2 * 86400 ? sfmt("%+.1f hours", diff / 3600)
                                                                  : sfmt("%+.1f days", diff / 86400);
            t2 += sfmt(", station clock %s (%s from this computer)", clock_text((double)e.stt, false).c_str(), off.c_str());
        }
        text_col(kDim, t2);
        uint64_t cc = 0, tei = 0;
        for (auto& p : e.pids) {
            cc += p.cc_errors;
            tei += p.tei;
        }
        if (cc || tei)
            text_col(kWarn, sfmt("%s continuity errors (lost packets), %s packets flagged with transport errors",
                                 thousands(cc).c_str(), thousands(tei).c_str()));
        if (ImGui::BeginTable("##pids", 8, tf | ImGuiTableFlags_Sortable | ImGuiTableFlags_SortTristate)) {
            ImGui::TableSetupColumn("PID", ImGuiTableColumnFlags_DefaultSort, 0, 0);
            ImGui::TableSetupColumn("Packets", ImGuiTableColumnFlags_PreferSortDescending, 0, 2);
            ImGui::TableSetupColumn("kb/s", ImGuiTableColumnFlags_PreferSortDescending, 0, 3);
            ImGui::TableSetupColumn("Share", ImGuiTableColumnFlags_PreferSortDescending, 0, 4);
            ImGui::TableSetupColumn("CC err.", ImGuiTableColumnFlags_PreferSortDescending, 0, 5);
            ImGui::TableSetupColumn("TEI", ImGuiTableColumnFlags_PreferSortDescending, 0, 6);
            ImGui::TableSetupColumn("Scr.", ImGuiTableColumnFlags_PreferSortDescending, 0, 7);
            ImGui::TableSetupColumn("What", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_NoSort, 0, 1);
            ImGui::TableHeadersRow();
            std::vector<PidStat> rows = e.pids;
            if (ImGuiTableSortSpecs* ss = ImGui::TableGetSortSpecs()) {
                if (ss->SpecsCount > 0) {
                    const int col = (int)ss->Specs[0].ColumnUserID;
                    const bool asc = ss->Specs[0].SortDirection == ImGuiSortDirection_Ascending;
                    auto key = [col](const PidStat& p) -> double {
                        switch (col) {
                            case 2: return (double)p.packets;
                            case 3: return p.kbps;
                            case 4: return (double)p.packets;
                            case 5: return (double)p.cc_errors;
                            case 6: return (double)p.tei;
                            case 7: return p.scrambled ? 1 : 0;
                            default: return p.pid;
                        }
                    };
                    std::stable_sort(rows.begin(), rows.end(), [&](const PidStat& x, const PidStat& y) {
                        return asc ? key(x) < key(y) : key(x) > key(y);
                    });
                }
            }
            for (auto& p : rows) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("0x%04x %4d", p.pid, p.pid);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(thousands(p.packets).c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%.1f", p.kbps);
                ImGui::TableNextColumn();
                ImGui::Text("%.2f %%", e.ts_packets ? 100.0 * (double)p.packets / (double)e.ts_packets : 0.0);
                ImGui::TableNextColumn();
                text_col(p.cc_errors ? kWarn : kFaint, thousands(p.cc_errors));
                ImGui::TableNextColumn();
                text_col(p.tei ? kBad : kFaint, thousands(p.tei));
                ImGui::TableNextColumn();
                text_col(p.scrambled ? kWarn : kFaint, p.scrambled ? "yes" : "no");
                ImGui::TableNextColumn();
                ImGui::PushTextWrapPos(0);
                text_col(p.what.empty() ? kFaint : kText, p.what.empty() ? "(not in the tables)" : p.what);
                ImGui::PopTextWrapPos();
            }
            ImGui::EndTable();
        }
        note("Click a column header to sort. CC errors are gaps in a PID's continuity counter, which usually means "
             "lost packets.");
        if (!e.vchannels.empty()) {
            section(f_body_, "Virtual channels (PSIP)");
            if (ImGui::BeginTable("##vct", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV)) {
                ImGui::TableSetupColumn("Channel", ImGuiTableColumnFlags_WidthFixed);
                ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
                for (auto c : {"Program", "Source ID", "Type", "Flags"}) ImGui::TableSetupColumn(c, ImGuiTableColumnFlags_WidthFixed);
                ImGui::TableHeadersRow();
                for (auto& v : e.vchannels) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%d.%d", v.major, v.minor);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(v.long_name.empty() ? v.name.c_str() : (v.name + " (" + v.long_name + ")").c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", v.program);
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", v.source_id);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(vct_type_name(v.service_type));
                    ImGui::TableNextColumn();
                    std::string fl;
                    if (v.hidden) fl += "hidden ";
                    if (v.hide_guide) fl += "no guide ";
                    if (v.access_controlled) fl += "access controlled ";
                    if (v.tsid && e.tsid >= 0 && v.tsid != e.tsid) fl += sfmt("TSID 0x%04x", v.tsid);
                    ImGui::TextUnformatted(fl.c_str());
                }
                ImGui::EndTable();
            }
        }
        if (!e.programs.empty()) {
            section(f_body_, "Programs (PAT / PMT)");
            if (ImGui::BeginTable("##pmt", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV)) {
                ImGui::TableSetupColumn("Program", ImGuiTableColumnFlags_WidthFixed);
                ImGui::TableSetupColumn("PMT PID", ImGuiTableColumnFlags_WidthFixed);
                ImGui::TableSetupColumn("PCR PID", ImGuiTableColumnFlags_WidthFixed);
                ImGui::TableSetupColumn("Streams", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableHeadersRow();
                for (auto& kv2 : e.programs) {
                    const ProgramInfo& p = kv2.second;
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%d%s", p.number, p.encrypted ? " (encrypted)" : "");
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%04x", p.pmt_pid);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%04x", p.pcr_pid);
                    ImGui::TableNextColumn();
                    std::string es;
                    for (auto& x : p.es) {
                        es += (es.empty() ? "" : ", ") + sfmt("0x%04x type 0x%02x", x.pid, x.type);
                        if (!x.lang.empty()) es += " " + x.lang;
                    }
                    ImGui::PushTextWrapPos(0);
                    ImGui::TextUnformatted(es.c_str());
                    ImGui::PopTextWrapPos();
                }
                ImGui::EndTable();
            }
        }
    }
    if (e.ip_packets > 0) {
        section(f_body_, "IP (ATSC 3.0 link layer)");
        ImGui::Text("%.2f Mb/s, %s packets, %zu UDP flows", e.ip_mbps, thousands(e.ip_packets).c_str(), e.flows.size());
        if (ImGui::BeginTable("##flows", 5, tf | ImGuiTableFlags_Sortable)) {
            ImGui::TableSetupColumn("Destination", ImGuiTableColumnFlags_DefaultSort, 0, 0);
            ImGui::TableSetupColumn("Packets", ImGuiTableColumnFlags_PreferSortDescending, 0, 2);
            ImGui::TableSetupColumn("Data", ImGuiTableColumnFlags_PreferSortDescending, 0, 3);
            ImGui::TableSetupColumn("kb/s", ImGuiTableColumnFlags_PreferSortDescending, 0, 4);
            ImGui::TableSetupColumn("What", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_NoSort, 0, 1);
            ImGui::TableHeadersRow();
            std::vector<FlowStat> rows = e.flows;
            if (ImGuiTableSortSpecs* ss = ImGui::TableGetSortSpecs()) {
                if (ss->SpecsCount > 0) {
                    const int col = (int)ss->Specs[0].ColumnUserID;
                    const bool asc = ss->Specs[0].SortDirection == ImGuiSortDirection_Ascending;
                    auto key = [col](const FlowStat& f) -> double {
                        switch (col) {
                            case 2: return (double)f.packets;
                            case 3: return (double)f.bytes;
                            case 4: return f.kbps;
                            default: return (double)f.ip * 65536.0 + f.port;
                        }
                    };
                    std::stable_sort(rows.begin(), rows.end(), [&](const FlowStat& x, const FlowStat& y) {
                        return asc ? key(x) < key(y) : key(x) > key(y);
                    });
                }
            }
            for (auto& f : rows) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%s:%d", ip_text(f.ip).c_str(), f.port);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(thousands(f.packets).c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(human_size(f.bytes).c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%.1f", f.kbps);
                ImGui::TableNextColumn();
                ImGui::PushTextWrapPos(0);
                text_col(f.what.empty() ? kFaint : kText, f.what.empty() ? "(not in the service list)" : f.what);
                ImGui::PopTextWrapPos();
            }
            ImGui::EndTable();
        }
        if (e.lls.packets) {
            const auto& L = e.lls;
            section(f_body_, "Low-level signalling (LLS)");
            if (ImGui::BeginTable("##lls", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit,
                                  ImVec2(0, table_h(L.tables.size())))) {
                for (auto c : {"Table", "Carried", "Group", "Version", "Received", "Size"}) ImGui::TableSetupColumn(c);
                ImGui::TableHeadersRow();
                const double now = atscrx::now_seconds();
                for (auto& t : L.tables) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%02X %s", t.id, atscrx::a3::lls_table_name(t.id));
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(t.id == 0xFE ? "wrapper (CMS signature)" : t.in_signed ? "signed" : "plain");
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", t.group);
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", t.version);
                    ImGui::TableNextColumn();
                    ImGui::Text("%s (%.0f s ago)", thousands(t.count).c_str(), std::max(0.0, now - t.last_t));
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(human_size(t.bytes).c_str());
                }
                ImGui::EndTable();
            }
            note(sfmt("%s LLS packets, %d group(s)%s%s. IP fragments %s, reassembled %s. Signatures are not verified.",
                      thousands(L.packets).c_str(), std::max(1, L.group_count),
                      L.bsid >= 0 ? sfmt(", BSID %d", L.bsid).c_str() : "",
                      L.last_error.empty() ? "" : (". Problem: " + L.last_error).c_str(),
                      thousands(e.ip_fragments).c_str(), thousands(e.ip_reassembled).c_str())
                     .c_str());
            for (auto& kv : L.slt_xml)
                if (ImGui::TreeNode(sfmt("SLT document, LLS group %d (%s)##sltx%d", kv.first,
                                         human_size(kv.second.size()).c_str(), kv.first)
                                        .c_str())) {
                    ImGui::PushFont(f_small_);
                    ImGui::PushTextWrapPos(0);
                    ImGui::TextUnformatted(kv.second.c_str(), kv.second.c_str() + std::min<size_t>(kv.second.size(), 16384));
                    ImGui::PopTextWrapPos();
                    ImGui::PopFont();
                    if (ImGui::SmallButton(sfmt("Copy##sltc%d", kv.first).c_str())) ImGui::SetClipboardText(kv.second.c_str());
                    ImGui::TreePop();
                }
            if (!L.systime_xml.empty() && ImGui::TreeNode("SystemTime document##st")) {
                ImGui::PushFont(f_small_);
                ImGui::PushTextWrapPos(0);
                ImGui::TextUnformatted(L.systime_xml.c_str());
                ImGui::PopTextWrapPos();
                ImGui::PopFont();
                ImGui::TreePop();
            }
        }
        if (!e.services.empty()) {
            section(f_body_, "Services (SLT)");
            if (ImGui::BeginTable("##slt", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV)) {
                ImGui::TableSetupColumn("Service", ImGuiTableColumnFlags_WidthFixed);
                ImGui::TableSetupColumn("Channel", ImGuiTableColumnFlags_WidthFixed);
                ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
                for (auto c : {"Category", "Signalling", "Flags"}) ImGui::TableSetupColumn(c, ImGuiTableColumnFlags_WidthFixed);
                ImGui::TableHeadersRow();
                for (auto& v : e.services) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", v.id);
                    ImGui::TableNextColumn();
                    ImGui::Text("%d.%d", v.major, v.minor);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(v.name.c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(category_name(v.category));
                    ImGui::TableNextColumn();
                    if (!v.broadcast) ImGui::TextUnformatted("broadband only");
                    else
                        ImGui::Text("%s %s:%d%s", v.protocol == 1 ? "ROUTE" : v.protocol == 2 ? "MMTP" : "?",
                                    v.sls_ip.c_str(), v.sls_port, v.sls_plp >= 0 ? sfmt(" PLP %d", v.sls_plp).c_str() : "");
                    ImGui::TableNextColumn();
                    std::string fl;
                    if (v.is_protected) fl += "protected (DRM) ";
                    if (v.broadband_required) fl += "needs internet ";
                    if (v.hidden) fl += "hidden ";
                    if (e.lls.slt_xml.size() > 1) fl += sfmt("group %d", v.group);
                    text_col(v.is_protected ? kWarn : kText, fl);
                }
                ImGui::EndTable();
            }
        }
        if (e.have_feed && e.feed.mmt) {
            const FeedDiag& f = e.feed;
            const auto& ms = f.mmt_stats;
            section(f_body_, "Selected service (MMT)");
            if (kv_begin("##mmt", 240 * s)) {
                std::string sv = sfmt("%d", f.service);
                for (auto& v : e.services)
                    if (v.id == f.service)
                        sv += sfmt(" (%d.%d %s, MMTP %s:%d)", v.major, v.minor, v.name.c_str(), v.sls_ip.c_str(),
                                   v.sls_port);
                kv("Service", sv);
                kv("Package", ms.package_id.empty() ? std::string("(no complete MPT yet)")
                                                    : ms.package_id + sfmt(", MPT version %d", ms.mpt_version),
                   ms.package_id.empty() ? kWarn : 0);
                kv("MMTP packets", sfmt("%s (%s), %s damaged, %s unsupported, %s AL-FEC repair",
                                        thousands(ms.packets).c_str(), human_size(ms.bytes).c_str(),
                                        thousands(ms.bad).c_str(), thousands(ms.unsupported).c_str(),
                                        thousands(ms.repair).c_str()),
                   ms.bad ? kWarn : 0);
                kv("Signalling", sfmt("%s messages: %s MPT, %s PA, %s ATSC 3.0, %s signed, %s other; %s errors",
                                      thousands(ms.messages).c_str(), thousands(ms.mpt).c_str(),
                                      thousands(ms.pa).c_str(), thousands(ms.atsc3).c_str(),
                                      thousands(ms.signed_msgs).c_str(), thousands(ms.other).c_str(),
                                      thousands(ms.sig_errors).c_str()),
                   ms.sig_errors ? kWarn : 0);
                kv("Rebuilt", sfmt("%s fragments, %s initializations", thousands(ms.fragments).c_str(),
                                   thousands(ms.inits).c_str()));
                if (!ms.last_error.empty()) kv("Last problem", ms.last_error, kWarn);
                ImGui::EndTable();
            }
            if (!f.mmt_assets.empty() &&
                ImGui::BeginTable("##assets", 9, tf | ImGuiTableFlags_ScrollX, ImVec2(0, table_h(f.mmt_assets.size())))) {
                const struct {
                    const char* name;
                    float w;
                } cols[] = {{"packet_id", 75}, {"Asset", 170}, {"Kind", 70},  {"Codec", 90},  {"Language", 80},
                            {"MPUs", 160},     {"Lost", 70},   {"Timing", 110}, {"Position", 80}};
                for (auto& c : cols) ImGui::TableSetupColumn(c.name, ImGuiTableColumnFlags_WidthFixed, c.w * s);
                ImGui::TableHeadersRow();
                for (auto& a : f.mmt_assets) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", a.packet_id);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(a.asset_id.empty() ? "-" : a.asset_id.c_str());
                    if (ImGui::IsItemHovered() && (!a.name.empty() || a.role >= 0))
                        ImGui::SetTooltip("%s%s%s", a.name.c_str(), a.name.empty() ? "" : "\n",
                                          a.role >= 0 ? sfmt("role %d %s", a.role,
                                                             atscrx::a3::MmtReceiver::role_name(a.kind, a.role)).c_str()
                                                      : "");
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(a.kind.empty() ? "?" : a.kind.c_str());
                    ImGui::TableNextColumn();
                    text_col(a.prot ? kWarn : kText, a.codec.empty() ? a.type : a.codec + (a.prot ? " (DRM)" : ""));
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(a.lang.empty() ? "" : lang_name(a.lang).c_str());
                    ImGui::TableNextColumn();
                    text_col(a.partial || a.dropped > 1 ? kWarn : a.complete ? kGood : kDim,
                             sfmt("%s ok, %s partial, %s dropped", thousands(a.complete).c_str(),
                                  thousands(a.partial).c_str(), thousands(a.dropped).c_str()));
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s MPUs seen, last %u (%.3f s)\nok / partial / dropped count movie "
                                          "fragments (one per MPU, as a rule); dropped: nothing to build them from "
                                          "(joined mid-MPU, lost metadata or random access point)\n%s media bytes "
                                          "zero-filled\n%s MPU timestamps received\nhint sample: %d bytes",
                                          thousands(a.mpus).c_str(), a.last_mpu, a.mpu_seconds,
                                          thousands(a.missing_bytes).c_str(), thousands(a.timestamps).c_str(), a.hint);
                    ImGui::TableNextColumn();
                    text_col(a.lost ? kWarn : kFaint, thousands(a.lost));
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(a.timing == 1   ? "MPU timestamp"
                                           : a.timing == 2 ? "continuous"
                                           : a.timing == 3 ? "estimated"
                                                           : "-");
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(a.position > 0 ? sfmt("%.1f s", a.position).c_str() : "-");
                }
                ImGui::EndTable();
            }
            if (!f.mmt_contents.empty()) {
                std::string sc;
                for (auto& c : f.mmt_contents)
                    sc += sfmt("%s%s v%d (%s, %s times)", sc.empty() ? "" : "; ",
                               atscrx::a3::MmtReceiver::content_type_name(c.type), c.version,
                               human_size(c.bytes).c_str(), thousands(c.count).c_str());
                if (kv_begin("##mmtc", 240 * s)) {
                    kv("ATSC 3.0 signalling", sc);
                    ImGui::EndTable();
                }
            }
        } else if (e.have_feed) {
            const FeedDiag& f = e.feed;
            section(f_body_, "Selected service (ROUTE / DASH)");
            if (kv_begin("##feed", 240 * s)) {
                std::string sv = sfmt("%d", f.service);
                for (auto& v : e.services)
                    if (v.id == f.service) sv += sfmt(" (%d.%d %s)", v.major, v.minor, v.name.c_str());
                kv("Service", sv);
                kv("Signalling", std::string("SLS ") + (f.have_sls ? "received" : "waiting") + ", MPD " +
                                     (f.have_mpd ? sfmt("received (%s)", human_size(f.mpd_bytes).c_str()) : "waiting"),
                   f.have_mpd ? 0 : kWarn);
                kv("ROUTE packets", thousands(f.route.packets));
                kv("Objects", sfmt("%s complete (%s signalling), %s repeats ignored, %s given up",
                                   thousands(f.route.objects).c_str(), thousands(f.route.sls_objects).c_str(),
                                   thousands(f.route.repeats).c_str(), thousands(f.route.dropped).c_str()),
                   f.route.dropped ? kWarn : 0);
                kv("Open", sfmt("%zu transport sessions, %zu objects in progress", f.route.flows, f.route.pending));
                ImGui::EndTable();
            }
            if (!f.comps.empty() &&
                ImGui::BeginTable("##comps", 8, tf | ImGuiTableFlags_ScrollX, ImVec2(0, table_h(f.comps.size())))) {
                const struct {
                    const char* name;
                    float w;
                } cols[] = {{"Component", 100}, {"Codec", 130}, {"Language", 90}, {"State", 100},
                            {"Segments", 80},   {"Delivered", 90}, {"Buffered", 80},  {"Dropped", 75}};
                for (auto& c : cols) ImGui::TableSetupColumn(c.name, ImGuiTableColumnFlags_WidthFixed, c.w * s);
                ImGui::TableHeadersRow();
                for (auto& c : f.comps) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%s %s", c.kind.c_str(), c.rep_id.c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(c.codecs.c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(lang_name(c.lang).c_str());
                    ImGui::TableNextColumn();
                    const char* stt = c.prot ? "protected" : !c.started ? "waiting" : !c.playable ? "not playable" : "playing";
                    text_col(c.prot || !c.playable ? kWarn : c.started ? kGood : kDim, stt);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(thousands(c.segments).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(human_size(c.bytes_out).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(human_size(c.buffered).c_str());
                    ImGui::TableNextColumn();
                    text_col(c.dropped ? kWarn : kFaint, human_size(c.dropped));
                }
                ImGui::EndTable();
            }
        }
        // AC-4 decoded here (ROUTE or MMT)
        if (e.have_feed)
            for (auto& c : e.feed.comps) {
                if (!c.ac4) continue;
                section(f_body_, "AC-4 decoder");
                if (kv_begin("##ac4", 240 * s)) {
                    kv("Stream", c.codecs + (c.lang.empty() ? "" : ", " + lang_name(c.lang)));
                    if (c.ac4_failed || c.ac4_unsupported)
                        kv("State", c.ac4_error.empty() ? "cannot decode this stream" : c.ac4_error, kBad);
                    else
                        kv("State", c.ac4_frames ? "decoding" : "waiting for frames", c.ac4_frames ? kGood : kDim);
                    if (c.ac4_channels)
                        kv("Output", sfmt("%s, %.0f Hz", channel_layout(c.ac4_mask, c.ac4_channels).c_str(), c.ac4_rate));
                    kv("Frames", sfmt("%s decoded, %d errors", thousands(c.ac4_frames).c_str(), c.ac4_errors),
                       c.ac4_errors ? kWarn : 0);
                    ImGui::EndTable();
                }
            }
    }
}

// ===========================================================================
// Player
void Ui::diag_player() {
    const float s = scale_;
    const PlayerState ps = c_.player->state();
    section(f_body_, "State");
    if (kv_begin("##pl", 230 * s)) {
        kv("State", ps.idle ? "idle" : ps.paused ? "paused" : "playing");
        if (ps.live) {
            kv("Behind live", sfmt("%.1f s", ps.behind()));
            kv("Seekable buffer", sfmt("%.1f s (%.1f to %.1f)", ps.buf_end - ps.buf_start, ps.buf_start, ps.buf_end));
        }
        if (!ps.last_error.empty()) kv("Last error", ps.last_error, kBad);
        ImGui::EndTable();
    }
    if (!ps.tracks.empty()) {
        section(f_body_, "Tracks");
        if (ImGui::BeginTable("##tracks", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
            for (auto c : {"", "Type", "Codec", "Language", "Details", "Title"}) ImGui::TableSetupColumn(c);
            ImGui::TableHeadersRow();
            for (auto& t : ps.tracks) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                text_col(t.selected ? kGood : kFaint, t.selected ? "on" : sfmt("%d", t.id));
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(t.type.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(t.codec.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(lang_name(t.lang).c_str());
                ImGui::TableNextColumn();
                if (t.w) ImGui::Text("%dx%d", t.w, t.h);
                else if (t.channels) ImGui::TextUnformatted(channel_layout(0, t.channels).c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(t.title.c_str());
            }
            ImGui::EndTable();
        }
    }
    std::string cur;
    bool open = false;
    for (size_t i = 0; i < dprops_.size(); i++) {
        const auto& p = dprops_[i];
        if (p.section != cur) {
            if (open) ImGui::EndTable();
            open = false;
            cur = p.section;
            section(f_body_, cur.c_str());
            open = kv_begin(("##pp" + cur).c_str(), 230 * s);
        }
        if (open) kv(p.name.c_str(), p.value, p.value == "-" ? kFaint : 0);
    }
    if (open) ImGui::EndTable();
    note("Read from mpv twice a second.");
}

// ===========================================================================
// Log
void Ui::diag_log() {
    const float s = scale_;
    static const char* levels[] = {"Errors", "Warnings", "Info", "Verbose", "Debug"};
    ImGui::SetNextItemWidth(130 * s);
    ImGui::Combo("##lmin", &log_min_, levels, 5);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Show messages up to this level");
    ImGui::SameLine();
    ImGui::Checkbox("Receiver", &log_rx_);
    ImGui::SameLine();
    ImGui::Checkbox("mpv", &log_mpv_);
    ImGui::SameLine();
    ImGui::Checkbox("App", &log_app_);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(std::max(120 * s, ImGui::GetContentRegionAvail().x - 260 * s));
    ImGui::InputTextWithHint("##lfind", "filter", log_find_, sizeof log_find_);
    ImGui::SameLine();
    ImGui::Checkbox("Follow", &log_follow_);
    ImGui::SameLine();
    const bool copy = ImGui::Button("Copy");
    ImGui::SameLine();
    if (ImGui::Button("Clear")) {
        applog_clear();
        log_seq_ = ~0ull;
    }
    // what gets recorded
    ImGui::AlignTextToFramePadding();
    text_col(kDim, "Detail:");
    ImGui::SameLine();
    static const char* rxl[] = {"receiver: info", "receiver: verbose", "receiver: debug"};
    int rx = applog_receiver_detail() - 1;
    ImGui::SetNextItemWidth(180 * s);
    if (ImGui::Combo("##rxl", &rx, rxl, 3)) applog_set_receiver_detail(rx + 1);
    ImGui::SameLine();
    static const char* mpvl[] = {"error", "warn", "info", "v"};
    static const char* mpvn[] = {"mpv: errors", "mpv: warnings", "mpv: info", "mpv: verbose"};
    int ml = 1;
    for (int i = 0; i < 4; i++)
        if (c_.player->log_level() == mpvl[i]) ml = i;
    ImGui::SetNextItemWidth(180 * s);
    if (ImGui::Combo("##mpvl", &ml, mpvn, 4)) c_.player->set_log_level(mpvl[ml]);

    // read and filter again only when something changed
    const uint64_t seq = applog_last_seq();
    std::string find = log_find_;
    std::transform(find.begin(), find.end(), find.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    const std::string key = sfmt("%d%d%d%d|", log_min_, log_rx_, log_mpv_, log_app_) + find;
    if (seq != log_seq_ || key != log_key_) {
        if (seq != log_seq_) log_all_ = applog_lines();
        log_seq_ = seq;
        log_key_ = key;
        log_shown_.clear();
        for (size_t i = 0; i < log_all_.size(); i++) {
            const LogLine& l = log_all_[i];
            if (l.level > log_min_) continue;
            const bool is_rx = l.src == "rx", is_mpv = l.src.rfind("mpv", 0) == 0;
            if ((is_rx && !log_rx_) || (is_mpv && !log_mpv_) || (!is_rx && !is_mpv && !log_app_)) continue;
            if (!find.empty()) {
                std::string t = l.src + " " + l.text;
                std::transform(t.begin(), t.end(), t.begin(), [](unsigned char c) { return (char)std::tolower(c); });
                if (t.find(find) == std::string::npos) continue;
            }
            log_shown_.push_back(i);
        }
    }
    std::vector<const LogLine*> v;
    v.reserve(log_shown_.size());
    for (size_t i : log_shown_) v.push_back(&log_all_[i]);
    if (copy) {
        std::string out;
        for (auto* l : v)
            out += clock_text(l->wall, true) + " " + applog_level_name(l->level) + " " + l->src + ": " + l->text + "\n";
        ImGui::SetClipboardText(out.c_str());
        toast(sfmt("%zu log lines copied", v.size()), 2);
    }
    ImGui::BeginChild("##loglines", ImVec2(0, 0), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
    ImGui::PushFont(f_small_);
    ImGuiListClipper clip;
    clip.Begin((int)v.size());
    while (clip.Step()) {
        for (int i = clip.DisplayStart; i < clip.DisplayEnd; i++) {
            const LogLine& l = *v[(size_t)i];
            const ImU32 c = l.level == LL_ERROR ? kBad : l.level == LL_WARN ? kWarn : l.level >= LL_VERBOSE ? kDim : kText;
            text_col(kFaint, clock_text(l.wall, true));
            ImGui::SameLine();
            text_col(l.src == "rx" ? kAccent : l.src == "app" ? kGood : kViolet, l.src);
            ImGui::SameLine();
            text_col(c, l.text);
        }
    }
    if (log_follow_ && ImGui::GetScrollY() < ImGui::GetScrollMaxY()) ImGui::SetScrollHereY(1.0f);
    ImGui::PopFont();
    ImGui::EndChild();
}

// ===========================================================================
// report
std::string Ui::diag_report() {
    std::string r;
    auto line = [&](const std::string& x) {
        r += x;
        r += '\n';
    };
    auto head = [&](const char* x) {
        r += '\n';
        line(x);
        line(std::string(strlen(x), '-'));
    };
    const time_t now = time(nullptr);
    struct tm lt;
    localtime_r(&now, &lt);
    char tb[64];
    strftime(tb, sizeof tb, "%Y-%m-%d %H:%M:%S %Z", &lt);
    line(std::string("ATSC TV ") + ATSCRX_VERSION + " diagnostics report, " + tb);

    const TunerDiag& d = dt_;
    const SignalInfo& sig = d.sig;
    head("Tuner");
    line(sfmt("RF %d (%.3f MHz), %s, %s", sig.rf, sig.freq_hz / 1e6,
              sig.standard == 1 ? "ATSC 1.0" : sig.standard == 3 ? "ATSC 3.0" : sig.standard == -1 ? "no signal" : "detecting",
              sig.locked ? "locked" : "not locked"));
    line(sfmt("SNR %.1f dB, carrier offset %+.0f Hz, clock %+.2f ppm, input %.1f dBFS", sig.snr_db, sig.cfo_hz, sig.ppm,
              sig.level_dbfs));
    line(sfmt("Packets/blocks %llu, errors %llu, %.0f s since tuning", (unsigned long long)sig.packets,
              (unsigned long long)sig.errors, sig.since_tune));
    if (!sig.detail.empty()) line(sig.detail);
    if (!sig.source.empty()) line("Source: " + sig.source);
    line("Gain: " + d.gains);
    line(sfmt("Sample rate %.3f MS/s, peak %.1f dBFS, clipping %.3f %%, DC I %+.3f %% Q %+.3f %%", d.sample_rate / 1e6,
              d.peak > 0 ? 20 * std::log10(d.peak) : -100.0, d.clip_pct, d.dc_i * 100, d.dc_q * 100));
    line(std::string("Watching: ") + (c_.engine->watching() ? c_.engine->current().number() + " " + c_.engine->current().name
                                                            : c_.engine->inspecting() ? "nothing (inspecting)" : "nothing"));
    if (!d.spectrum_db.empty()) {
        head("Spectrum (dBFS per bin, 128 points, lowest frequency first)");
        const double fs = d.sample_rate > 0 ? d.sample_rate : 10e6;
        line(sfmt("From %.3f to %.3f MHz", (d.center_hz - fs / 2) / 1e6, (d.center_hz + fs / 2) / 1e6));
        const size_t n = d.spectrum_db.size();
        std::string row;
        for (size_t i = 0; i < 128; i++) {
            float m = -300;
            for (size_t k = i * n / 128; k < (i + 1) * n / 128; k++) m = std::max(m, d.spectrum_db[k]);
            row += sfmt("%.0f%s", m, i % 16 == 15 ? "\n" : " ");
        }
        r += row;
    }
    if (d.demod == 1 && d.a1.valid) {
        const auto& a = d.a1;
        const auto& st = d.st1;
        head("ATSC 1.0 demodulator");
        line(sfmt("Pilot %s (%+.0f Hz), segment sync %s, field sync %s", st.pilot_locked ? "locked" : "no",
                  st.pilot_offset_hz, st.seg_locked ? "locked" : "no", st.field_locked ? "locked" : "no"));
        line(sfmt("SNR %.1f dB, MSE training %.4f data %.4f, clock %+.2f ppm, pilot %.1f dB, DC %.3f", st.snr_db,
                  a.mse_train, a.mse_dd, st.symbol_rate_ppm, a.pilot_db, a.dc));
        line(sfmt("Segments %llu (lost %llu), fields %llu (lost %llu)", (unsigned long long)a.segments,
                  (unsigned long long)a.seg_losses, (unsigned long long)a.fields, (unsigned long long)a.field_losses));
        line(sfmt("RS packets %llu, corrected %llu, uncorrectable %llu", (unsigned long long)st.packets,
                  (unsigned long long)st.corrected, (unsigned long long)st.uncorrectable));
        const float main = a.ffe.empty() ? 1.f : std::max(1e-6f, std::fabs(a.ffe[(size_t)a.ffe_main]));
        std::string taps;
        for (size_t k = 0; k < a.ffe.size(); k++) taps += sfmt("%.4f%s", a.ffe[k] / main, k + 1 < a.ffe.size() ? " " : "");
        line(sfmt("FFE taps (main %d, normalised): ", a.ffe_main) + taps);
        taps.clear();
        for (size_t k = 0; k < a.dfe.size(); k++) taps += sfmt("%.4f%s", a.dfe[k] / main, k + 1 < a.dfe.size() ? " " : "");
        line("DFE taps (oldest decision first): " + taps);
    }
    if (d.demod == 3) {
        const auto& a = d.a3;
        const auto& st = d.st3;
        head("ATSC 3.0 demodulator");
        line(sfmt("Frames %llu (%.2f/s), L1 failures %llu, SNR %.1f dB, CFO %+.0f Hz, clock %+.2f ppm",
                  (unsigned long long)st.frames, a.frame_rate, (unsigned long long)st.l1_fail, st.snr_db, st.cfo_hz,
                  st.clock_ppm));
        if (a.valid) {
            line(sfmt("Bootstrap: minor %d, EA %d, %s, sample rate %.3f MHz, next frame %s, preamble %d (%s, GI %d, "
                      "Dx %d, L1B mode %d), quality %.2f",
                      a.bs_minor, a.bs_ea_wake, bw_name(a.bs_bw), a.baseband_rate / 1e6, mttn_text(a.bs_mttn).c_str(),
                      a.bs_ps, fft_name(a.pre_fft), a.pre_gi, a.pre_dx, a.pre_l1b_mode, a.bs_quality));
            line(a.l1_text);
            for (auto& p : a.plps) {
                if (p.unsupported) {
                    line(sfmt("PLP %d: %s %s %s layer %d: not decoded (%s)", p.id, atscrx::a3::mod_name(p.mod),
                              atscrx::a3::rate_name(p.cod), fec_name(p.fec_type), p.layer, p.note.c_str()));
                    continue;
                }
                const auto& L = p.link;
                line(sfmt("PLP %d link: BBP %llu bad %llu no-start %llu ext %llu (%llu bytes); ALP %llu err %llu resync "
                          "%llu; types ip %llu comp %llu sig %llu ext %llu ts %llu; concat %llu seg %llu lost %llu sid "
                          "%llu hext %llu%s",
                          p.id, (unsigned long long)L.bbp, (unsigned long long)L.bbp_bad,
                          (unsigned long long)L.no_start, (unsigned long long)L.bbp_ext,
                          (unsigned long long)L.ext_bytes, (unsigned long long)L.alp, (unsigned long long)L.alp_err,
                          (unsigned long long)L.resync, (unsigned long long)L.by_type[0],
                          (unsigned long long)L.by_type[2], (unsigned long long)L.by_type[4],
                          (unsigned long long)L.by_type[6], (unsigned long long)L.by_type[7],
                          (unsigned long long)L.concat, (unsigned long long)L.segments,
                          (unsigned long long)L.seg_lost, (unsigned long long)L.sid, (unsigned long long)L.hdr_ext,
                          p.layer ? sfmt("; LDM enhanced %.1f dB below PLP %d, cancelled %llu sliced %llu", p.ldm_db,
                                         p.ldm_core, (unsigned long long)p.ldm_cancelled,
                                         (unsigned long long)p.ldm_sliced)
                                        .c_str()
                                  : ""));
                for (auto& m : p.lmt)
                    line(sfmt("  LMT v%d: PLP %d %s:%d -> %s:%d%s%s", p.lmt_version, m.plp, ip_text(m.src).c_str(),
                              m.sport, ip_text(m.dst).c_str(), m.dport, m.sid >= 0 ? sfmt(" SID %d", m.sid).c_str() : "",
                              m.context >= 0 ? sfmt(" ctx %d", m.context).c_str() : ""));
                auto it = plp_mbps_.find(p.id);
                line(sfmt("PLP %d%s: %s %s %s, TI %s, %d cells; blocks %llu ok %llu, avg LDPC iterations %.2f, BCH "
                          "fixed %llu, IP %llu, TS %llu, MER %.1f dB, %.2f Mb/s",
                          p.id, p.lls ? " (LLS)" : "", atscrx::a3::mod_name(p.mod), atscrx::a3::rate_name(p.cod),
                          fec_name(p.fec_type), ti_name(p.ti_mode), p.size, (unsigned long long)p.blocks,
                          (unsigned long long)p.blocks_ok, p.blocks ? (double)p.iters / p.blocks : 0.0,
                          (unsigned long long)p.bch_fixed, (unsigned long long)p.ip, (unsigned long long)p.ts, p.mer_db,
                          it != plp_mbps_.end() ? it->second : 0.0));
            }
            if (!a.delay_db.empty()) {
                std::string pk;
                for (size_t i = 0; i < a.delay_db.size(); i++)
                    if (a.delay_db[i] > -25 && (i == 0 || a.delay_db[i] >= a.delay_db[i - 1]) &&
                        (i + 1 == a.delay_db.size() || a.delay_db[i] >= a.delay_db[i + 1]))
                        pk += sfmt("%s%+.2f us %.1f dB", pk.empty() ? "" : ", ",
                                   a.delay_t0_us + a.delay_dt_us * (double)i, a.delay_db[i]);
                line(sfmt("Delay profile peaks above -25 dB (guard %.1f us): ", a.guard_us) + pk);
            }
        }
    }
    const EngineDiag& e = de_;
    if (e.ts_packets) {
        head("Transport stream");
        line(sfmt("%.2f Mb/s, %llu packets, TSID %d, PAT %s, VCT %s, %d EIT tables", e.ts_mbps,
                  (unsigned long long)e.ts_packets, e.tsid, e.have_pat ? "yes" : "no", e.have_vct ? "yes" : "no",
                  e.eit_tables));
        for (auto& p : e.pids)
            line(sfmt("PID 0x%04x %-44s %10llu pkts %9.1f kb/s  CC %llu  TEI %llu%s", p.pid, p.what.c_str(),
                      (unsigned long long)p.packets, p.kbps, (unsigned long long)p.cc_errors,
                      (unsigned long long)p.tei, p.scrambled ? "  scrambled" : ""));
        for (auto& v : e.vchannels)
            line(sfmt("VCT %d.%d %s program %d source %d type %d%s", v.major, v.minor, v.name.c_str(), v.program,
                      v.source_id, v.service_type, v.access_controlled ? " access-controlled" : ""));
    }
    if (e.ip_packets) {
        head("IP");
        line(sfmt("%.2f Mb/s, %llu packets", e.ip_mbps, (unsigned long long)e.ip_packets));
        for (auto& f : e.flows)
            line(sfmt("%s:%d  %-40s %10llu pkts %12llu bytes %9.1f kb/s", ip_text(f.ip).c_str(), f.port, f.what.c_str(),
                      (unsigned long long)f.packets, (unsigned long long)f.bytes, f.kbps));
        line(sfmt("IP fragments %llu, reassembled %llu", (unsigned long long)e.ip_fragments,
                  (unsigned long long)e.ip_reassembled));
        {
            const auto& L = e.lls;
            line(sfmt("LLS: %llu packets, %llu bad, %llu SignedMultiTables, %d group(s), BSID %d%s%s",
                      (unsigned long long)L.packets, (unsigned long long)L.bad, (unsigned long long)L.signed_tables,
                      L.group_count, L.bsid, L.last_error.empty() ? "" : ", last problem: ", L.last_error.c_str()));
            for (auto& t : L.tables)
                line(sfmt("  LLS table 0x%02X %s%s group %d version %d: %llu received, %zu bytes", t.id,
                          atscrx::a3::lls_table_name(t.id), t.in_signed ? " (signed)" : "", t.group, t.version,
                          (unsigned long long)t.count, t.bytes));
            for (auto& kv : L.slt_xml) {
                line(sfmt("SLT document, group %d:", kv.first));
                std::string x = kv.second.substr(0, 6000);
                size_t a = 0;
                while (a < x.size()) {
                    size_t b = x.find('\n', a);
                    if (b == std::string::npos) b = x.size();
                    std::string ln = x.substr(a, b - a);
                    if (!ln.empty() && ln.back() == '\r') ln.pop_back();
                    if (!ln.empty()) line("  " + ln);
                    a = b + 1;
                }
            }
        }
        for (auto& v : e.services)
            line(sfmt("SLT service %d: %d.%d %s, %s, %s %s:%d%s%s%s%s group %d", v.id, v.major, v.minor, v.name.c_str(),
                      category_name(v.category),
                      !v.broadcast ? "broadband" : v.protocol == 1 ? "ROUTE" : v.protocol == 2 ? "MMTP" : "?",
                      v.sls_ip.c_str(), v.sls_port, v.is_protected ? ", protected" : "", v.hidden ? ", hidden" : "",
                      v.broadband_required ? ", broadband required" : "",
                      v.sls_plp >= 0 ? sfmt(", SLS PLP %d", v.sls_plp).c_str() : "", v.group));
        if (e.have_feed && e.feed.mmt) {
            const FeedDiag& f = e.feed;
            const auto& ms = f.mmt_stats;
            line(sfmt("Feed: service %d MMT, package '%s' MPT version %d; MMTP packets %llu (%llu bytes) bad %llu "
                      "unsupported %llu repair %llu; messages %llu (MPT %llu PA %llu ATSC %llu signed %llu other %llu) "
                      "errors %llu; fragments %llu inits %llu%s%s",
                      f.service, ms.package_id.c_str(), ms.mpt_version, (unsigned long long)ms.packets,
                      (unsigned long long)ms.bytes, (unsigned long long)ms.bad, (unsigned long long)ms.unsupported,
                      (unsigned long long)ms.repair, (unsigned long long)ms.messages, (unsigned long long)ms.mpt,
                      (unsigned long long)ms.pa, (unsigned long long)ms.atsc3, (unsigned long long)ms.signed_msgs,
                      (unsigned long long)ms.other, (unsigned long long)ms.sig_errors, (unsigned long long)ms.fragments,
                      (unsigned long long)ms.inits, ms.last_error.empty() ? "" : "; last problem: ",
                      ms.last_error.c_str()));
            for (auto& a : f.mmt_assets)
                line(sfmt("  asset packet_id %d %s:%d '%s' %s %s/%s [%s] role %d: %llu packets lost %llu; MPUs %llu "
                          "(%llu complete, %llu partial, %llu dropped), %llu bytes zero-filled, %llu timestamps, "
                          "hint %d, timing %d, last MPU %u (%.3f s), at %.3f s",
                          a.packet_id, a.ip ? sfmt("%u.%u.%u.%u", a.ip >> 24, (a.ip >> 16) & 255, (a.ip >> 8) & 255,
                                                   a.ip & 255).c_str() : "?",
                          a.port, a.asset_id.c_str(), a.kind.c_str(), a.type.c_str(), a.codec.c_str(), a.lang.c_str(),
                          a.role, (unsigned long long)a.packets, (unsigned long long)a.lost,
                          (unsigned long long)a.mpus, (unsigned long long)a.complete, (unsigned long long)a.partial,
                          (unsigned long long)a.dropped, (unsigned long long)a.missing_bytes,
                          (unsigned long long)a.timestamps, a.hint, a.timing, a.last_mpu, a.mpu_seconds, a.position));
            for (auto& c : f.mmt_contents)
                line(sfmt("  ATSC 3.0 message content 0x%04x %s version %d '%s': %zu bytes, %llu times", c.type,
                          atscrx::a3::MmtReceiver::content_type_name(c.type), c.version, c.uri.c_str(), c.bytes,
                          (unsigned long long)c.count));
            for (auto& c : f.comps)
                line(sfmt("  %s %s %s [%s]: %s, %llu fragments, %llu bytes out, %zu buffered, %llu dropped%s",
                          c.kind.c_str(), c.rep_id.c_str(), c.codecs.c_str(), c.lang.c_str(),
                          c.prot ? "protected" : !c.started ? "waiting" : !c.playable ? "not playable" : "playing",
                          (unsigned long long)c.segments, (unsigned long long)c.bytes_out, c.buffered,
                          (unsigned long long)c.dropped,
                          c.ac4 ? sfmt("; AC-4 %d ch %.0f Hz, %llu frames, %d errors%s%s", c.ac4_channels, c.ac4_rate,
                                       (unsigned long long)c.ac4_frames, c.ac4_errors, c.ac4_failed ? ", failed: " : "",
                                       c.ac4_error.c_str())
                                      .c_str()
                                : ""));
        } else if (e.have_feed) {
            const FeedDiag& f = e.feed;
            line(sfmt("Feed: service %d, SLS %s, MPD %s (%zu bytes); ROUTE packets %llu objects %llu (SLS %llu, "
                      "signed envelopes %llu, entity mode %llu) repeats %llu dropped %llu, %zu sessions, %zu pending",
                      f.service, f.have_sls ? "yes" : "no", f.have_mpd ? "yes" : "no", f.mpd_bytes,
                      (unsigned long long)f.route.packets, (unsigned long long)f.route.objects,
                      (unsigned long long)f.route.sls_objects, (unsigned long long)f.route.signed_sls,
                      (unsigned long long)f.route.entity_objects, (unsigned long long)f.route.repeats,
                      (unsigned long long)f.route.dropped, f.route.flows, f.route.pending));
            for (auto& c : f.comps)
                line(sfmt("  %s %s %s [%s]: %s, %llu segments, %llu bytes out, %zu buffered, %llu dropped%s", c.kind.c_str(),
                          c.rep_id.c_str(), c.codecs.c_str(), c.lang.c_str(),
                          c.prot ? "protected" : !c.started ? "waiting" : !c.playable ? "not playable" : "playing",
                          (unsigned long long)c.segments, (unsigned long long)c.bytes_out, c.buffered,
                          (unsigned long long)c.dropped,
                          c.ac4 ? sfmt("; AC-4 %d ch %.0f Hz, %llu frames, %d errors%s%s", c.ac4_channels, c.ac4_rate,
                                       (unsigned long long)c.ac4_frames, c.ac4_errors, c.ac4_failed ? ", failed: " : "",
                                       c.ac4_error.c_str())
                                      .c_str()
                                : ""));
        }
    }
    head("Player");
    for (auto& p : dprops_) line(p.section + " / " + p.name + ": " + p.value);
    head("Channel list");
    for (auto& c : c_.channels->all())
        line(sfmt("%s %s  RF %d ATSC %s%s%s%s", c.number().c_str(), c.name.c_str(), c.rf, c.standard == 3 ? "3.0" : "1.0",
                  c.hidden ? " hidden" : "", c.encrypted ? " encrypted" : "",
                  c.limit.empty() ? "" : (" " + c.limit).c_str()));
    head("Log (last 300 lines)");
    const auto lines = applog_lines();
    for (size_t i = lines.size() > 300 ? lines.size() - 300 : 0; i < lines.size(); i++)
        line(clock_text(lines[i].wall, true) + " " + applog_level_name(lines[i].level) + " " + lines[i].src + ": " +
             lines[i].text);
    return r;
}

bool Ui::diag_save_report(const std::string& path_in, std::string* saved) {
    std::string path = path_in;
    if (path.empty()) {
        const char* home = getenv("HOME");
        std::string dir = home ? home : ".";
        struct stat sb;
        if (stat((dir + "/Desktop").c_str(), &sb) == 0 && S_ISDIR(sb.st_mode)) dir += "/Desktop";
        const time_t now = time(nullptr);
        struct tm lt;
        localtime_r(&now, &lt);
        char tb[64];
        strftime(tb, sizeof tb, "%Y-%m-%d %H%M%S", &lt);
        path = dir + "/ATSC TV diagnostics " + tb + ".txt";
    }
    if (!diag_freeze_) {
        dt_ = c_.engine->tuner_diag();
        de_ = c_.engine->diag();
        dprops_ = c_.player->diag_props();
    }
    const std::string text = diag_report();
    FILE* f = fopen(path.c_str(), "w");
    if (!f) {
        if (saved) *saved = path + ": " + strerror(errno);
        return false;
    }
    const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
    fclose(f);
    if (saved) *saved = path;
    applog(LL_INFO, "app", "Diagnostics report saved to " + path);
    return ok;
}

}  // namespace tv
