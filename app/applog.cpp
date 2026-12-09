// SPDX-License-Identifier: GPL-3.0-or-later
#include "applog.h"

#include "common.h"

#include <sys/time.h>

#include <cstring>
#include <deque>
#include <mutex>

namespace tv {

namespace {
constexpr size_t kMaxLines = 4000;
std::mutex g_m;
std::deque<LogLine> g_lines;
uint64_t g_seq = 0;
int g_rx_detail = 1;

double wall_now() {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return (double)tv.tv_sec + tv.tv_usec * 1e-6;
}

// receiver levels: 0 error, 1 info, 2 verbose, 3 debug
void rx_hook(int level, const char* text) {
    int lv = level <= 0 ? LL_ERROR : level == 1 ? LL_INFO : level == 2 ? LL_VERBOSE : LL_DEBUG;
    // the library logs problems at info level with words that say so
    if (lv == LL_INFO && text && (strstr(text, "warning") || strstr(text, "failed") || strstr(text, "error")))
        lv = LL_WARN;
    applog(lv, "rx", text ? text : "");
}
}  // namespace

void applog_init() {
    atscrx::set_log_hook(rx_hook);
    atscrx::g_log_capture = g_rx_detail;
}

void applog(int level, const std::string& src, const std::string& text) {
    LogLine l;
    l.wall = wall_now();
    l.level = level;
    l.src = src;
    l.text = text;
    while (!l.text.empty() && (l.text.back() == '\n' || l.text.back() == '\r')) l.text.pop_back();
    std::lock_guard<std::mutex> lk(g_m);
    l.seq = ++g_seq;
    g_lines.push_back(std::move(l));
    while (g_lines.size() > kMaxLines) g_lines.pop_front();
}

void applog_set_receiver_detail(int lv) {
    g_rx_detail = lv < 1 ? 1 : lv > 3 ? 3 : lv;
    atscrx::g_log_capture = g_rx_detail;
}

int applog_receiver_detail() { return g_rx_detail; }

std::vector<LogLine> applog_lines() {
    std::lock_guard<std::mutex> lk(g_m);
    return std::vector<LogLine>(g_lines.begin(), g_lines.end());
}

uint64_t applog_last_seq() {
    std::lock_guard<std::mutex> lk(g_m);
    return g_seq;
}

void applog_clear() {
    std::lock_guard<std::mutex> lk(g_m);
    g_lines.clear();
}

const char* applog_level_name(int level) {
    switch (level) {
        case LL_ERROR: return "error";
        case LL_WARN: return "warn";
        case LL_INFO: return "info";
        case LL_VERBOSE: return "verbose";
        default: return "debug";
    }
}

}  // namespace tv
