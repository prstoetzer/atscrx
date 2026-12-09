// SPDX-License-Identifier: GPL-3.0-or-later
//
// ATSC TV: a television viewer for the Airspy Mini (ATSC 1.0 and 3.0).
// SDL2 window + OpenGL, libmpv for playback, Dear ImGui for the interface.
#include "ac4audio.h"
#include "common.h"
#include "engine.h"
#include "imgui.h"
#include "imgui_impl_opengl3.h"
#include "imgui_impl_sdl2.h"
#include "io.h"
#include "model.h"
#include "player.h"
#include "png.h"
#include "ui.h"
#include "applog.h"

#include <SDL.h>
#include <SDL_opengl.h>
#include <mpv/client.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>


#ifndef ATSCRX_VERSION
#define ATSCRX_VERSION "0.5.0"
#endif

using namespace tv;

namespace {

Uint32 g_wake_event = 0;

void* gl_proc(void*, const char* name) { return SDL_GL_GetProcAddress(name); }

void usage() {
    fprintf(stderr,
            "ATSC TV - watch ATSC 1.0 and ATSC 3.0 television with an Airspy Mini\n\n"
            "Usage: atsctv [options]\n"
            "  --virtual DIR     use recordings in DIR as RF channels instead of the Airspy\n"
            "                    (rf<N>.ts, rf<N>.cs16 / .cf32 at 10 MS/s, rf<N>_6M.cs16, rf<N>.pcap)\n"
            "  --channel KEY|N.M start on this channel\n"
            "  --windowed W H    window size\n"
            "  --fullscreen      start full screen\n"
            "  --null-audio      no audio output (testing)\n"
            "  --autotest FILE   run a UI script (wait/key/text/shot/quit lines; for testing)\n"
            "  --check           load every library, list versions and decoders, then exit\n"
            "  --version         print the version\n"
            "  -v                verbose logging (repeat for more)\n");
}

void print_version() {
    printf("ATSC TV %s (AC-4 audio decoder %s)\n", ATSCRX_VERSION, ac4_supported() ? "built in" : "not built");
}

bool has_decoder(const mpv_node& list, const char* codec) {
    if (list.format != MPV_FORMAT_NODE_ARRAY) return false;
    for (int i = 0; i < list.u.list->num; i++) {
        const mpv_node& e = list.u.list->values[i];
        if (e.format != MPV_FORMAT_NODE_MAP) continue;
        for (int k = 0; k < e.u.list->num; k++)
            if (!strcmp(e.u.list->keys[k], "codec") && e.u.list->values[k].format == MPV_FORMAT_STRING &&
                !strcmp(e.u.list->values[k].u.string, codec))
                return true;
    }
    return false;
}

// --check: start SDL and libmpv without opening a window and report what is
// there. tools/macos/build_app.sh runs it inside the finished app bundle (with
// DYLD_PRINT_LIBRARIES) to prove the bundle does not need Homebrew.
int run_check() {
    bool ok = true;
    print_version();
    SDL_version sv;
    SDL_GetVersion(&sv);
    printf("SDL %d.%d.%d", sv.major, sv.minor, sv.patch);
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        printf(", video FAILED: %s\n", SDL_GetError());
        ok = false;
    } else {
        printf(", video driver %s\n", SDL_GetCurrentVideoDriver());
        SDL_Quit();
    }
    unsigned long api = mpv_client_api_version();
    printf("libmpv client API %lu.%lu", api >> 16, api & 0xffff);
    mpv_handle* h = mpv_create();
    if (!h) {
        printf(": mpv_create FAILED\ncheck FAILED\n");
        return 1;
    }
    for (auto kv : {std::pair<const char*, const char*>{"vo", "null"}, {"ao", "null"}, {"config", "no"},
                    {"load-scripts", "no"}, {"terminal", "no"}})
        mpv_set_option_string(h, kv.first, kv.second);
    if (mpv_initialize(h) < 0) {
        printf(": initialisation FAILED\n");
        ok = false;
    } else {
        char* mv = mpv_get_property_string(h, "mpv-version");
        char* fv = mpv_get_property_string(h, "ffmpeg-version");
        printf(", %s, FFmpeg %s\n", mv ? mv : "?", fv ? fv : "?");
        mpv_free(mv);
        mpv_free(fv);
        std::string missing;
        mpv_node list;
        if (mpv_get_property(h, "decoder-list", MPV_FORMAT_NODE, &list) >= 0) {
            for (const char* c : {"mpeg2video", "h264", "hevc", "ac3", "eac3", "aac", "mp2", "flac", "pcm_s16le"})
                if (!has_decoder(list, c)) missing += std::string(missing.empty() ? "" : " ") + c;
            mpv_free_node_contents(&list);
        } else {
            missing = "(no decoder list)";
        }
        printf("FFmpeg decoders for ATSC: %s\n", missing.empty() ? "all present" : ("MISSING " + missing).c_str());
        if (!missing.empty()) ok = false;
    }
    mpv_terminate_destroy(h);
    printf("Airspy: %s\n", atscrx::airspy_describe().c_str());
    printf("Settings: %s\nRecordings: %s\n", config_dir().c_str(), default_rec_dir().c_str());
    printf("check %s\n", ok ? "passed" : "FAILED");
    return ok ? 0 : 1;
}

struct Script {
    struct Cmd {
        std::string op, arg;
    };
    std::vector<Cmd> cmds;
    size_t pos = 0;
    double next = 0;
    bool load(const std::string& path) {
        std::ifstream f(path);
        if (!f) return false;
        std::string line;
        while (std::getline(f, line)) {
            size_t a = line.find_first_not_of(" \t");
            if (a == std::string::npos || line[a] == '#') continue;
            line = line.substr(a);
            size_t sp = line.find(' ');
            cmds.push_back({line.substr(0, sp), sp == std::string::npos ? "" : line.substr(sp + 1)});
        }
        return true;
    }
};

void push_key(SDL_Keycode k, Uint16 mod) {
    SDL_Event e{};
    e.type = SDL_KEYDOWN;
    e.key.keysym.sym = k;
    e.key.keysym.mod = mod;
    e.key.keysym.scancode = SDL_GetScancodeFromKey(k);
    e.key.state = SDL_PRESSED;
    SDL_PushEvent(&e);
    e.type = SDL_KEYUP;
    e.key.state = SDL_RELEASED;
    SDL_PushEvent(&e);
}

}  // namespace

int main(int argc, char** argv) {
    std::string virtual_dir, start_channel, autotest;
    int win_w = 0, win_h = 0;
    bool fullscreen = false, null_audio = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--virtual" && i + 1 < argc) virtual_dir = argv[++i];
        else if (a == "--channel" && i + 1 < argc) start_channel = argv[++i];
        else if (a == "--windowed" && i + 2 < argc) {
            win_w = atoi(argv[++i]);
            win_h = atoi(argv[++i]);
        } else if (a == "--fullscreen") fullscreen = true;
        else if (a == "--null-audio") null_audio = true;
        else if (a == "--autotest" && i + 1 < argc) autotest = argv[++i];
        else if (a == "-v") atscrx::g_verbose++;
        else if (a == "--version") {
            print_version();
            return 0;
        } else if (a == "--check") {
            return run_check();
        } else if (a == "-h" || a == "--help") {
            usage();
            return 0;
        } else if (a.compare(0, 5, "-psn_") == 0) {
            // macOS Finder process serial number
        } else {
            fprintf(stderr, "unknown option %s\n", a.c_str());
            usage();
            return 1;
        }
    }

    applog_init();
    applog(LL_INFO, "app", std::string("ATSC TV ") + ATSCRX_VERSION + " starting");
    Settings settings;
    settings.load();
    if (!virtual_dir.empty()) settings.virtual_dir = virtual_dir;
    if (win_w > 0) {
        settings.win_w = win_w;
        settings.win_h = win_h;
    }
    ChannelList channels;
    channels.load();
    Guide guide;
    guide.load();
    Schedule schedule;
    schedule.load();

    // ---- window + GL
    SDL_SetHint(SDL_HINT_VIDEO_HIGHDPI_DISABLED, "0");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_TIMER) != 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
#ifdef __APPLE__
    const char* glsl = "#version 150";
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
#else
    const char* glsl = "#version 130";
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
#endif
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    // Testing: pretend to be a Retina display with this many pixels per point
    // (the window is made that much larger and the interface lays out in
    // points, as on a Mac); 1 = off
    int hidpi_test = 1;
    if (const char* e = getenv("ATSCTV_TEST_HIDPI")) hidpi_test = std::max(1, std::min(4, atoi(e)));
    SDL_Window* win = SDL_CreateWindow("ATSC TV", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       settings.win_w * hidpi_test, settings.win_h * hidpi_test,
                                       SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!win) {
        fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
        return 1;
    }
    // the interface is laid out for at least this much room (points)
    SDL_SetWindowMinimumSize(win, 800 * hidpi_test, 500 * hidpi_test);
    SDL_GLContext gl = SDL_GL_CreateContext(win);
    if (!gl) {
        fprintf(stderr, "OpenGL context: %s\n", SDL_GetError());
        return 1;
    }
    SDL_GL_MakeCurrent(win, gl);
    SDL_GL_SetSwapInterval(1);
    g_wake_event = SDL_RegisterEvents(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard;
    ImGui_ImplSDL2_InitForOpenGL(win, gl);
    ImGui_ImplOpenGL3_Init(glsl);

    // ---- player
    // A software OpenGL renderer (no GPU driver, a VM, Mesa llvmpipe) is far
    // too slow for mpv's default scaling pipeline and its float render
    // targets are unreliable there, so fall back to plain rendering.
    const char* gl_renderer = (const char*)glGetString(GL_RENDERER);
    std::string renderer = gl_renderer ? gl_renderer : "";
    const bool software_gl = renderer.find("llvmpipe") != std::string::npos ||
                             renderer.find("softpipe") != std::string::npos ||
                             renderer.find("Software") != std::string::npos ||
                             renderer.find("SVGA3D") != std::string::npos;
    if (atscrx::g_verbose || software_gl)
        fprintf(stderr, "OpenGL renderer: %s%s\n", renderer.c_str(), software_gl ? " (software: simple video scaling)" : "");
    Player player;
    if (!player.init(gl_proc, nullptr, null_audio, software_gl)) {
        fprintf(stderr, "libmpv initialisation failed\n");
        return 1;
    }
    player.set_wakeup([] {
        SDL_Event e{};
        e.type = g_wake_event;
        SDL_PushEvent(&e);
    });
    player.set_option("deinterlace", settings.deinterlace);

    // ---- engine + UI
    Engine engine(settings, channels, guide, schedule);
    AppCtx ctx;
    ctx.settings = &settings;
    ctx.channels = &channels;
    ctx.guide = &guide;
    ctx.schedule = &schedule;
    ctx.engine = &engine;
    ctx.player = &player;
    ctx.virtual_tuner = !settings.virtual_dir.empty();
    bool is_fs = false;
    ctx.set_fullscreen = [&](bool on) {
        SDL_SetWindowFullscreen(win, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
        is_fs = on;
    };
    ctx.is_fullscreen = [&] { return is_fs; };
    bool running = true;
    ctx.quit = [&] { running = false; };
    std::string title_now;
    ctx.set_title = [&](const std::string& t) {
        if (t == title_now) return;
        title_now = t;
        SDL_SetWindowTitle(win, t.c_str());
    };
    std::string err;
    if (!engine.start(&err)) ctx.tuner_error = err;
    Ui ui(ctx);
    if (!start_channel.empty()) {
        Channel ch;
        int maj = 0, min = 0;
        if (channels.find(start_channel, ch) ||
            (sscanf(start_channel.c_str(), "%d.%d", &maj, &min) == 2 && channels.find_number(maj, min, ch)))
            settings.last_channel = ch.key();
    }
    if (fullscreen || settings.fullscreen) ctx.set_fullscreen(true);

    Script script;
    if (!autotest.empty() && !script.load(autotest)) {
        fprintf(stderr, "cannot read %s\n", autotest.c_str());
        return 1;
    }
    std::string shot_path;
    bool started = false;
    double last_click = 0;

    while (running) {
        // ---- events
        SDL_Event ev;
        bool got = SDL_WaitEventTimeout(&ev, 15);
        while (got) {
            if (hidpi_test > 1) {  // pixels to points, as SDL does on a Mac
                if (ev.type == SDL_MOUSEMOTION) {
                    ev.motion.x /= hidpi_test;
                    ev.motion.y /= hidpi_test;
                } else if (ev.type == SDL_MOUSEBUTTONDOWN || ev.type == SDL_MOUSEBUTTONUP) {
                    ev.button.x /= hidpi_test;
                    ev.button.y /= hidpi_test;
                }
            }
            ImGui_ImplSDL2_ProcessEvent(&ev);
            switch (ev.type) {
                case SDL_QUIT: running = false; break;
                case SDL_WINDOWEVENT:
                    if (ev.window.event == SDL_WINDOWEVENT_CLOSE) running = false;
                    break;
                case SDL_KEYDOWN:
                    if (!io.WantTextInput) ui.on_key(ev.key);
                    break;
                case SDL_MOUSEMOTION: {
                    // the first event only tells where the pointer is (SDL sends one
                    // when the window appears under it): react to real movement
                    static int px = -1, py = -1;
                    if (px >= 0 && (ev.motion.x != px || ev.motion.y != py)) ui.on_mouse_activity();
                    px = ev.motion.x;
                    py = ev.motion.y;
                    break;
                }
                case SDL_MOUSEBUTTONDOWN:
                    ui.on_mouse_activity();
                    if (ev.button.button == SDL_BUTTON_LEFT && ev.button.clicks == 2 && !io.WantCaptureMouse)
                        ui.on_double_click();
                    (void)last_click;
                    break;
                case SDL_MOUSEWHEEL:
                    if (!io.WantCaptureMouse) ui.on_mouse_wheel((float)ev.wheel.y);
                    break;
                default: break;
            }
            got = SDL_PollEvent(&ev);
        }
        player.poll();

        // ---- autotest script
        if (script.pos < script.cmds.size() && atscrx::now_seconds() >= script.next) {
            const auto& c = script.cmds[script.pos++];
            if (c.op == "wait") script.next = atscrx::now_seconds() + atof(c.arg.c_str());
            else if (c.op == "key") {
                Uint16 mod = 0;
                std::string k = c.arg;
                if (k.compare(0, 5, "ctrl+") == 0) {
                    mod = KMOD_LCTRL;
                    k = k.substr(5);
                }
                if (k.compare(0, 6, "shift+") == 0) {
                    mod |= KMOD_LSHIFT;
                    k = k.substr(6);
                }
                SDL_Keycode kc = SDL_GetKeyFromName(k.c_str());
                if (kc == SDLK_UNKNOWN) fprintf(stderr, "autotest: unknown key '%s'\n", k.c_str());
                else push_key(kc, mod);
            } else if (c.op == "text") {
                for (char ch : c.arg) {
                    char n[2] = {ch, 0};
                    SDL_Keycode kc = ch == '.' ? SDLK_PERIOD : SDL_GetKeyFromName(n);
                    if (kc != SDLK_UNKNOWN) push_key(kc, 0);
                }
            } else if (c.op == "shot") shot_path = c.arg;
            else if (c.op == "ui") ui.command(c.arg);
            else if (c.op == "quit") running = false;
            else if (c.op == "resize") {
                int rw = 0, rh = 0;
                if (sscanf(c.arg.c_str(), "%d %d", &rw, &rh) == 2)
                    SDL_SetWindowSize(win, rw * hidpi_test, rh * hidpi_test);
            } else if (c.op == "mpv") {
                fprintf(stderr, "[autotest] mpv %s -> %d\n", c.arg.c_str(), player.command_string(c.arg));
            } else if (c.op == "prop") fprintf(stderr, "[autotest] %s = %s\n", c.arg.c_str(), player.get_string(c.arg).c_str());
            else if (c.op == "log") {
                SignalInfo s = engine.signal();
                PlayerState ps = player.state();
                fprintf(stderr, "[autotest] %s: rf %d std %d locked %d snr %.1f pkts %llu | video %dx%d %s audio %s "
                                "| tracks %zu | wait '%s' | t=%.1f cache %.1f | buf %.1f-%.1f behind %.1f%s\n",
                        c.arg.c_str(), s.rf, s.standard, s.locked, s.snr_db, (unsigned long long)s.packets, ps.vw,
                        ps.vh, ps.video_codec.c_str(), ps.audio_codec.c_str(), ps.tracks.size(),
                        engine.waiting_reason().c_str(), ps.time_pos, ps.cache_secs, ps.buf_start, ps.cache_end,
                        ps.behind(), ps.paused ? " paused" : "");
                for (auto& t : ps.tracks)
                    fprintf(stderr, "[autotest]   track %d %s %s %s%s\n", t.id, t.type.c_str(), t.codec.c_str(),
                            t.lang.c_str(), t.selected ? " (selected)" : "");
            }
        }

        // ---- UI
        // window size in points (what the interface lays out in) and pixels
        int ww, wh, dw, dh;
        SDL_GetWindowSize(win, &ww, &wh);
        SDL_GL_GetDrawableSize(win, &dw, &dh);
        ww = std::max(1, ww / hidpi_test);
        wh = std::max(1, wh / hidpi_test);
        // Interface scale: grows with the window, but more slowly (a 14-inch
        // MacBook Pro at its default 1512 x 982 points gets about 0.89 full
        // screen and 0.78 in the default window), times the size setting.
        const double fit = std::min(ww / 1920.0, wh / 1200.0);
        const float want = (float)(std::max(0.7, std::min(1.8, std::sqrt(fit))) * settings.ui_scale);
        // fonts are rasterized at the backing resolution (Retina), everything
        // else is in points
        const float fb_scale = (float)dw / (float)ww;
        if (ui.fonts_need_rebuild(want, fb_scale)) {
            ui.build_fonts(want, fb_scale);
            io.FontGlobalScale = 1.0f / fb_scale;
        }
        if (!started) {
            ui.start();
            started = true;
        }
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        if (hidpi_test > 1) {
            io.DisplaySize = ImVec2((float)ww, (float)wh);
            io.DisplayFramebufferScale = ImVec2(fb_scale, fb_scale);
            int mx = 0, my = 0;
            SDL_GetMouseState(&mx, &my);
            io.AddMousePosEvent((float)mx / hidpi_test, (float)my / hidpi_test);
        }
        ImGui::NewFrame();
        ui.frame();
        ImGui::Render();
        SDL_ShowCursor(ui.wants_cursor() || !is_fs ? SDL_ENABLE : SDL_DISABLE);

        // ---- draw: video, then the interface
        glViewport(0, 0, dw, dh);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        player.render(dw, dh);
        glViewport(0, 0, dw, dh);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        if (!shot_path.empty()) {
            std::vector<uint8_t> px((size_t)dw * dh * 4);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(0, 0, dw, dh, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
            for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
            if (!write_png(shot_path, dw, dh, px.data(), true)) fprintf(stderr, "cannot write %s\n", shot_path.c_str());
            else fprintf(stderr, "[autotest] screenshot %s\n", shot_path.c_str());
            shot_path.clear();
        }
        SDL_GL_SwapWindow(win);
        player.report_swap();
    }

    // ---- shutdown
    if (!is_fs) {
        SDL_GetWindowSize(win, &settings.win_w, &settings.win_h);
        settings.win_w /= hidpi_test;
        settings.win_h /= hidpi_test;
    }
    settings.fullscreen = is_fs;
    if (engine.recording().active) engine.stop_recording();
    settings.save();
    channels.save();
    guide.save();
    schedule.save();
    player.shutdown();  // frees the mpv GL renderer while the context is current
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();
    SDL_GL_DeleteContext(gl);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
