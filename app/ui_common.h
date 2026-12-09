// SPDX-License-Identifier: GPL-3.0-or-later
// Colours and small drawing helpers shared by the interface files.
#pragma once

#include "common.h"
#include "imgui.h"

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace tv {
namespace uic {

constexpr ImU32 kAccent = IM_COL32(72, 160, 255, 255);
constexpr ImU32 kAccentDim = IM_COL32(40, 90, 160, 255);
constexpr ImU32 kText = IM_COL32(240, 243, 247, 255);
constexpr ImU32 kDim = IM_COL32(160, 170, 184, 255);
constexpr ImU32 kFaint = IM_COL32(110, 118, 130, 255);
constexpr ImU32 kRec = IM_COL32(235, 64, 64, 255);
constexpr ImU32 kGood = IM_COL32(90, 205, 125, 255);
constexpr ImU32 kWarn = IM_COL32(240, 185, 60, 255);
constexpr ImU32 kBad = IM_COL32(230, 80, 80, 255);
constexpr ImU32 kOrange = IM_COL32(255, 150, 60, 255);
constexpr ImU32 kViolet = IM_COL32(180, 130, 255, 255);
constexpr ImU32 kCell = IM_COL32(34, 40, 52, 235);
constexpr ImU32 kCellNow = IM_COL32(44, 54, 72, 240);
constexpr ImU32 kCellSel = IM_COL32(52, 110, 190, 255);

inline double now_s() { return atscrx::now_seconds(); }

// printf into a std::string
inline std::string sfmt(const char* f, ...) __attribute__((format(printf, 1, 2)));
inline std::string sfmt(const char* f, ...) {
    char b[512];
    va_list ap;
    va_start(ap, f);
    const int n = vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    if (n < 0) return "";
    if (n < (int)sizeof b) return std::string(b, (size_t)n);
    std::string s((size_t)n + 1, '\0');
    va_start(ap, f);
    vsnprintf(&s[0], s.size(), f, ap);
    va_end(ap);
    s.resize((size_t)n);
    return s;
}

inline ImVec4 col4(ImU32 c) { return ImGui::ColorConvertU32ToFloat4(c); }

// pixel size of a font as drawn (fonts are built at the backing resolution)
inline float fpx(const ImFont* f) { return f->FontSize * ImGui::GetIO().FontGlobalScale; }

constexpr ImGuiWindowFlags kOverlay = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                      ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                      ImGuiWindowFlags_NoNav;

inline std::string trunc_fit(const std::string& s, float width) {
    if (ImGui::CalcTextSize(s.c_str()).x <= width) return s;
    std::string t = s;
    while (!t.empty() && ImGui::CalcTextSize((t + "...").c_str()).x > width) {
        t.pop_back();
        while (!t.empty() && ((unsigned char)t.back() & 0xC0) == 0x80) t.pop_back();  // UTF-8 boundary
    }
    return t + "...";
}

inline std::string human_size(uint64_t b) {
    char s[32];
    if (b >= (1ull << 30)) snprintf(s, sizeof s, "%.2f GB", b / 1073741824.0);
    else if (b >= (1ull << 20)) snprintf(s, sizeof s, "%.1f MB", b / 1048576.0);
    else if (b >= 1024) snprintf(s, sizeof s, "%.1f KB", b / 1024.0);
    else snprintf(s, sizeof s, "%llu B", (unsigned long long)b);
    return s;
}

inline std::string lang_name(const std::string& l) {
    if (l == "eng" || l == "en") return "English";
    if (l == "spa" || l == "es") return "Spanish";
    if (l == "fre" || l == "fra" || l == "fr") return "French";
    if (l == "kor" || l == "ko") return "Korean";
    if (l == "vie" || l == "vi") return "Vietnamese";
    if (l == "chi" || l == "zho" || l == "zh") return "Chinese";
    return l;
}

inline void badge(const char* txt, ImU32 col) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImVec2 ts = ImGui::CalcTextSize(txt);
    float px = ts.y * 0.35f, py = ts.y * 0.12f;
    dl->AddRect(ImVec2(p.x, p.y - py), ImVec2(p.x + ts.x + 2 * px, p.y + ts.y + py), col, ts.y * 0.25f, 0, 1.5f);
    dl->AddText(ImVec2(p.x + px, p.y), col, txt);
    ImGui::Dummy(ImVec2(ts.x + 2 * px, ts.y));
}

// A panel centred in the display, w x h points at most and never larger than
// the display (with a margin). h = 0 fits the height to the content (up to
// the display). Pair with ImGui::End().
inline void panel_begin(const char* id, float w, float h, float s, ImGuiWindowFlags extra = 0) {
    const ImGuiIO& io = ImGui::GetIO();
    const float margin = 16 * s;
    const float maxw = std::max(100.f, io.DisplaySize.x - 2 * margin);
    const float maxh = std::max(100.f, io.DisplaySize.y - 2 * margin);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));
    if (h > 0) {
        ImGui::SetNextWindowSize(ImVec2(std::min(w, maxw), std::min(h, maxh)));
    } else {
        ImGui::SetNextWindowSize(ImVec2(std::min(w, maxw), 0));
        ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(maxw, maxh));
    }
    ImGui::Begin(id, nullptr, kOverlay | extra);
}

// Height a scrolling region may take in a panel made with h = 0 so that a
// footer of footer_h points still fits on the display.
inline float panel_room(float footer_h, float s) {
    const ImGuiIO& io = ImGui::GetIO();
    const ImGuiStyle& st = ImGui::GetStyle();
    const float maxh = io.DisplaySize.y - 2 * 16 * s;
    return std::max(60 * s, maxh - ImGui::GetCursorPosY() - footer_h - st.WindowPadding.y - st.ItemSpacing.y);
}

// height of one row of buttons plus the spacing above it
inline float footer_height() { return ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y; }

// Lays out items left to right and starts a new line when the next one (w
// points wide) would not fit in max_x (screen coordinates).
struct Flow {
    float max_x;
    bool first = true;
    explicit Flow(float right_edge) : max_x(right_edge) {}
    void next(float w) {
        if (!first) {
            const float x = ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x;
            if (x + w <= max_x) ImGui::SameLine();
        }
        first = false;
    }
};
inline float button_w(const char* label) {
    const char* end = strstr(label, "##");
    return ImGui::CalcTextSize(label, end).x + ImGui::GetStyle().FramePadding.x * 2;
}

// coloured text helpers
inline void text_col(ImU32 c, const char* s) {
    ImGui::PushStyleColor(ImGuiCol_Text, c);
    ImGui::TextUnformatted(s);
    ImGui::PopStyleColor();
}
inline void text_col(ImU32 c, const std::string& s) { text_col(c, s.c_str()); }

}  // namespace uic
}  // namespace tv
