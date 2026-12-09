// SPDX-License-Identifier: GPL-3.0-or-later
// In-memory log for the diagnostics window: the receiver library's messages,
// mpv's and the app's own, newest last, a few thousand lines.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace tv {

// 0 error, 1 warning, 2 info, 3 verbose, 4 debug
enum LogLevel { LL_ERROR = 0, LL_WARN, LL_INFO, LL_VERBOSE, LL_DEBUG };

struct LogLine {
    uint64_t seq = 0;
    double wall = 0;  // Unix time with fractions
    int level = LL_INFO;
    std::string src;  // "rx", "mpv/<module>", "app"
    std::string text;
};

// Hook the receiver library's log (call once at startup).
void applog_init();
void applog(int level, const std::string& src, const std::string& text);
// Receiver messages kept: 1 info (default), 2 verbose, 3 debug. Higher levels
// cost some CPU while the demodulators are busy.
void applog_set_receiver_detail(int lv);
int applog_receiver_detail();
std::vector<LogLine> applog_lines();  // everything kept, oldest first
uint64_t applog_last_seq();
void applog_clear();
const char* applog_level_name(int level);

}  // namespace tv
