/*
 * launcher_main.cpp -- Unified native PC Collection Launcher for
 * The ICO & Shadow of the Colossus Collection (PS3, BCUS98259).
 *
 * Replaces the disc's PS3 EBOOT.BIN title selector with a native Windows/Linux
 * launcher supporting:
 *   - Graphical SDL2 UI (keyboard, mouse, and DualSense/DualShock/XInput
 *     controller navigation; self-contained bitmap font, zero external assets)
 *   - Live detection of installed executables, decrypted ELFs, and PSARC data
 *   - Persistent per-game settings toggles (60 FPS, Skip MLAA, RSX renderer)
 *   - Headless CLI mode (--status, --ico, --sotc, --dry-run, --install-dir)
 */

#include "bluepoint_hle.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifdef BP_LAUNCHER_HAS_SDL2
#include <SDL.h>
#endif

namespace fs = std::filesystem;

struct GameStatus {
    std::string id;          /* "ico" or "sotc" */
    std::string title;
    std::string subtitle;
    fs::path    exe_path;
    fs::path    elf_path;
    fs::path    psarc_path;
    fs::path    ini_path;
    bool        has_exe   = false;
    bool        has_elf   = false;
    bool        has_psarc = false;
    bool        ready() const { return has_exe && has_elf && has_psarc; }
};

struct LauncherSettings {
    bool        fps60     = true;
    bool        skip_mlaa = true;
    std::string renderer  = "auto"; /* auto | d3d12 | vulkan | null */
};

static std::string exe_ext()
{
#if defined(_WIN32)
    return ".exe";
#else
    return "";
#endif
}

static GameStatus probe_game(const fs::path& root, const std::string& id)
{
    GameStatus st;
    st.id = id;
    if (id == "ico") {
        st.title      = "ICO";
        st.subtitle   = "BCUS98259  -  60 FPS CAPABLE";
        st.exe_path   = root / ("ico" + exe_ext());
        st.elf_path   = root / "data" / "ICO.elf";
        st.psarc_path = root / "vfs" / "PS3_GAME" / "USRDIR" / "ICO" / "ico.psarc";
        st.ini_path   = root / "ico.ini";
    } else {
        st.title      = "SHADOW OF THE COLOSSUS";
        st.subtitle   = "BCUS98259  -  BLUEPOINT HD ENGINE";
        st.exe_path   = root / ("sotc" + exe_ext());
        st.elf_path   = root / "data" / "SHADOW.elf";
        st.psarc_path = root / "vfs" / "PS3_GAME" / "USRDIR" / "SHADOW" / "nico.psarc";
        st.ini_path   = root / "sotc.ini";
    }
    st.has_exe   = fs::is_regular_file(st.exe_path);
    st.has_elf   = fs::is_regular_file(st.elf_path);
    st.has_psarc = fs::is_regular_file(st.psarc_path);
    return st;
}

static std::map<std::string, std::string> read_ini_map(const fs::path& p)
{
    std::map<std::string, std::string> out;
    std::ifstream in(p);
    std::string line;
    while (std::getline(in, line)) {
        auto first = line.find_first_not_of(" \t\r\n");
        if (first == std::string::npos || line[first] == ';' || line[first] == '#') continue;
        auto eq = line.find('=', first);
        if (eq == std::string::npos) continue;
        std::string k = line.substr(first, eq - first);
        std::string v = line.substr(eq + 1);
        while (!k.empty() && std::isspace((unsigned char)k.back())) k.pop_back();
        auto vfirst = v.find_first_not_of(" \t");
        v = (vfirst == std::string::npos) ? "" : v.substr(vfirst);
        while (!v.empty() && std::isspace((unsigned char)v.back())) v.pop_back();
        if (!k.empty()) out[k] = v;
    }
    return out;
}

static LauncherSettings load_launcher_settings(const fs::path& root)
{
    LauncherSettings cfg;
    auto m = read_ini_map(root / "ico.ini");
    if (m.count("ICO_60FPS"))     cfg.fps60     = (m["ICO_60FPS"] != "0");
    if (m.count("ICO_SKIP_MLAA")) cfg.skip_mlaa = (m["ICO_SKIP_MLAA"] != "0");
    if (m.count("PS3_RSX_BACKEND") && !m["PS3_RSX_BACKEND"].empty()) {
        cfg.renderer = m["PS3_RSX_BACKEND"];
    }
    return cfg;
}

static void save_setting_to_ini(const fs::path& ini_path, const std::string& key, const std::string& val)
{
    std::vector<std::string> lines;
    bool updated = false;
    {
        std::ifstream in(ini_path);
        std::string line;
        while (std::getline(in, line)) {
            auto eq = line.find('=');
            if (eq != std::string::npos) {
                std::string k = line.substr(0, eq);
                while (!k.empty() && std::isspace((unsigned char)k.back())) k.pop_back();
                auto f = k.find_first_not_of(" \t");
                if (f != std::string::npos) k = k.substr(f);
                if (k == key) {
                    lines.push_back(key + "=" + val);
                    updated = true;
                    continue;
                }
            }
            lines.push_back(line);
        }
    }
    if (!updated) {
        lines.push_back(key + "=" + val);
    }
    std::ofstream out(ini_path, std::ios::trunc);
    for (const auto& l : lines) {
        out << l << "\n";
    }
}

static int launch_game(const GameStatus& game, const LauncherSettings& cfg, bool dry_run)
{
    if (!game.ready()) {
        fprintf(stderr, "[launcher] %s is not ready to launch:\n", game.title.c_str());
        fprintf(stderr, "  executable (%s): %s\n", game.exe_path.string().c_str(), game.has_exe ? "OK" : "MISSING");
        fprintf(stderr, "  ELF        (%s): %s\n", game.elf_path.string().c_str(), game.has_elf ? "OK" : "MISSING");
        fprintf(stderr, "  PSARC data (%s): %s\n", game.psarc_path.string().c_str(), game.has_psarc ? "OK" : "MISSING");
        fprintf(stderr, "Run pipeline/recomp_pipeline.py build --game %s first.\n", game.id.c_str());
        return 1;
    }

    if (fs::exists(game.ini_path)) {
        if (game.id == "ico") {
            save_setting_to_ini(game.ini_path, "ICO_60FPS", cfg.fps60 ? "1" : "0");
            save_setting_to_ini(game.ini_path, "ICO_SKIP_MLAA", cfg.skip_mlaa ? "1" : "0");
        } else {
            save_setting_to_ini(game.ini_path, "SOTC_60FPS", cfg.fps60 ? "1" : "0");
        }
        if (cfg.renderer != "auto") {
            save_setting_to_ini(game.ini_path, "PS3_RSX_BACKEND", cfg.renderer);
        }
    }

    printf("[launcher] Launching %s: %s %s (fps60=%d skip_mlaa=%d renderer=%s)\n",
           game.title.c_str(), game.exe_path.string().c_str(), game.elf_path.string().c_str(),
           cfg.fps60 ? 1 : 0, cfg.skip_mlaa ? 1 : 0, cfg.renderer.c_str());

    if (dry_run) return 0;

#if defined(_WIN32)
    if (game.id == "ico") {
        SetEnvironmentVariableA("ICO_60FPS", cfg.fps60 ? "1" : "0");
        SetEnvironmentVariableA("ICO_SKIP_MLAA", cfg.skip_mlaa ? "1" : "0");
    } else {
        SetEnvironmentVariableA("SOTC_60FPS", cfg.fps60 ? "1" : "0");
    }
    if (cfg.renderer != "auto") {
        SetEnvironmentVariableA("PS3_RSX_BACKEND", cfg.renderer.c_str());
    }
    std::string cmdline = "\"" + game.exe_path.string() + "\" \"" + game.elf_path.string() + "\"";
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<char> mutable_cmd(cmdline.begin(), cmdline.end());
    mutable_cmd.push_back('\0');
    if (!CreateProcessA(NULL, mutable_cmd.data(), NULL, NULL, FALSE, 0, NULL,
                        game.exe_path.parent_path().string().c_str(), &si, &pi)) {
        fprintf(stderr, "[launcher] CreateProcessA failed (%lu)\n", (unsigned long)GetLastError());
        return 1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 0;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)exit_code;
#else
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        if (game.id == "ico") {
            setenv("ICO_60FPS", cfg.fps60 ? "1" : "0", 1);
            setenv("ICO_SKIP_MLAA", cfg.skip_mlaa ? "1" : "0", 1);
        } else {
            setenv("SOTC_60FPS", cfg.fps60 ? "1" : "0", 1);
        }
        if (cfg.renderer != "auto") {
            setenv("PS3_RSX_BACKEND", cfg.renderer.c_str(), 1);
        }
        std::string exe_s = game.exe_path.string();
        std::string elf_s = game.elf_path.string();
        char* const child_argv[] = {
            const_cast<char*>(exe_s.c_str()),
            const_cast<char*>(elf_s.c_str()),
            nullptr
        };
        execv(exe_s.c_str(), child_argv);
        perror("execv");
        _exit(127);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
#endif
}

static void print_status(const fs::path& root, const GameStatus& ico, const GameStatus& sotc, const LauncherSettings& cfg)
{
    printf("{\n");
    printf("  \"install_dir\": \"%s\",\n", root.generic_string().c_str());
    printf("  \"settings\": { \"fps60\": %s, \"skip_mlaa\": %s, \"renderer\": \"%s\" },\n",
           cfg.fps60 ? "true" : "false", cfg.skip_mlaa ? "true" : "false", cfg.renderer.c_str());
    const GameStatus* arr[2] = { &ico, &sotc };
    printf("  \"games\": {\n");
    for (int i = 0; i < 2; i++) {
        const GameStatus& g = *arr[i];
        printf("    \"%s\": { \"title\": \"%s\", \"ready\": %s, \"exe\": %s, \"elf\": %s, \"psarc\": %s }%s\n",
               g.id.c_str(), g.title.c_str(), g.ready() ? "true" : "false",
               g.has_exe ? "true" : "false", g.has_elf ? "true" : "false",
               g.has_psarc ? "true" : "false", (i == 0) ? "," : "");
    }
    printf("  }\n");
    printf("}\n");
}

#ifdef BP_LAUNCHER_HAS_SDL2
/* ---------------------------------------------------------------------------
 * Minimal 5x7 uppercase bitmap font (self-contained, zero external assets)
 * -----------------------------------------------------------------------*/
static const uint8_t* glyph5x7(char c)
{
    c = (char)std::toupper((unsigned char)c);
    static const struct { char ch; uint8_t rows[7]; } FONT[] = {
        {'A',{0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}}, {'B',{0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}},
        {'C',{0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}}, {'D',{0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}},
        {'E',{0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}}, {'F',{0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}},
        {'G',{0x0E,0x11,0x10,0x17,0x11,0x11,0x0E}}, {'H',{0x11,0x11,0x11,0x1F,0x11,0x11,0x11}},
        {'I',{0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}}, {'J',{0x07,0x02,0x02,0x02,0x12,0x12,0x0C}},
        {'K',{0x11,0x12,0x14,0x18,0x14,0x12,0x11}}, {'L',{0x10,0x10,0x10,0x10,0x10,0x10,0x1F}},
        {'M',{0x11,0x1B,0x15,0x15,0x11,0x11,0x11}}, {'N',{0x11,0x19,0x15,0x13,0x11,0x11,0x11}},
        {'O',{0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}}, {'P',{0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}},
        {'Q',{0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}}, {'R',{0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}},
        {'S',{0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}}, {'T',{0x1F,0x04,0x04,0x04,0x04,0x04,0x04}},
        {'U',{0x11,0x11,0x11,0x11,0x11,0x11,0x0E}}, {'V',{0x11,0x11,0x11,0x11,0x11,0x0A,0x04}},
        {'W',{0x11,0x11,0x11,0x15,0x15,0x1B,0x11}}, {'X',{0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}},
        {'Y',{0x11,0x11,0x0A,0x04,0x04,0x04,0x04}}, {'Z',{0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}},
        {'0',{0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}}, {'1',{0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}},
        {'2',{0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}}, {'3',{0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}},
        {'4',{0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}}, {'5',{0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}},
        {'6',{0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}}, {'7',{0x1F,0x01,0x02,0x04,0x08,0x08,0x08}},
        {'8',{0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}}, {'9',{0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}},
        {'-',{0x00,0x00,0x00,0x1F,0x00,0x00,0x00}}, {':',{0x00,0x04,0x04,0x00,0x04,0x04,0x00}},
        {'.',{0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}}, {'/',{0x01,0x02,0x02,0x04,0x08,0x08,0x10}},
        {'&',{0x0C,0x12,0x14,0x08,0x15,0x12,0x0D}}, {'[',{0x0E,0x08,0x08,0x08,0x08,0x08,0x0E}},
        {']',{0x0E,0x02,0x02,0x02,0x02,0x02,0x0E}}, {'(',{0x02,0x04,0x08,0x08,0x08,0x04,0x02}},
        {')',{0x08,0x04,0x02,0x02,0x02,0x04,0x08}}, {' ',{0x00,0x00,0x00,0x00,0x00,0x00,0x00}},
    };
    for (const auto& g : FONT) {
        if (g.ch == c) return g.rows;
    }
    return FONT[sizeof(FONT) / sizeof(FONT[0]) - 1].rows;
}

static void draw_text(SDL_Renderer* r, int x, int y, int scale, const std::string& text,
                      SDL_Color col)
{
    SDL_SetRenderDrawColor(r, col.r, col.g, col.b, col.a);
    int cx = x;
    for (char ch : text) {
        const uint8_t* rows = glyph5x7(ch);
        for (int row = 0; row < 7; row++) {
            for (int bit = 0; bit < 5; bit++) {
                if (rows[row] & (1u << (4 - bit))) {
                    SDL_Rect px{ cx + bit * scale, y + row * scale, scale, scale };
                    SDL_RenderFillRect(r, &px);
                }
            }
        }
        cx += 6 * scale;
    }
}

static std::string next_renderer(const std::string& cur)
{
    static const char* kModes[] = { "auto", "vulkan", "d3d12", "null" };
    for (int i = 0; i < 4; i++) {
        if (cur == kModes[i]) return kModes[(i + 1) % 4];
    }
    return "auto";
}

static int run_gui_launcher(const fs::path& root, GameStatus games[2], LauncherSettings& cfg, bool dry_run)
{
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) {
        fprintf(stderr, "[launcher] SDL_Init failed (%s). Use --ico, --sotc, or --status in headless mode.\n",
                SDL_GetError());
        return 1;
    }

    SDL_Window* win = SDL_CreateWindow(
        "The ICO & Shadow of the Colossus Collection (PS3 Recomp)",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        960, 560, SDL_WINDOW_SHOWN
    );
    if (!win) {
        fprintf(stderr, "[launcher] SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    SDL_Renderer* ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);

    SDL_GameController* pad = nullptr;
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        if (SDL_IsGameController(i)) {
            pad = SDL_GameControllerOpen(i);
            if (pad) break;
        }
    }

    int selected = 0;
    std::string notice = "SELECT A TITLE WITH ARROWS / D-PAD AND PRESS ENTER TO PLAY";
    bool running = true;
    int launch_idx = -1;

    const SDL_Rect cards[2] = { { 60, 120, 400, 290 }, { 500, 120, 400, 290 } };
    const SDL_Rect btn_fps  = { 60, 445, 210, 40 };
    const SDL_Rect btn_mlaa = { 290, 445, 250, 40 };
    const SDL_Rect btn_ren  = { 560, 445, 340, 40 };

    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                running = false;
            } else if (ev.type == SDL_KEYDOWN) {
                switch (ev.key.keysym.sym) {
                case SDLK_ESCAPE: running = false; break;
                case SDLK_LEFT:  case SDLK_a: selected = 0; break;
                case SDLK_RIGHT: case SDLK_d: selected = 1; break;
                case SDLK_1: cfg.fps60 = !cfg.fps60; break;
                case SDLK_2: cfg.skip_mlaa = !cfg.skip_mlaa; break;
                case SDLK_3: cfg.renderer = next_renderer(cfg.renderer); break;
                case SDLK_RETURN: case SDLK_SPACE:
                    if (games[selected].ready()) { launch_idx = selected; running = false; }
                    else notice = "NOT INSTALLED YET - RUN PIPELINE/RECOMP_PIPELINE.PY BUILD";
                    break;
                default: break;
                }
            } else if (ev.type == SDL_CONTROLLERBUTTONDOWN) {
                switch (ev.cbutton.button) {
                case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  selected = 0; break;
                case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: selected = 1; break;
                case SDL_CONTROLLER_BUTTON_B: running = false; break;
                case SDL_CONTROLLER_BUTTON_X: cfg.fps60 = !cfg.fps60; break;
                case SDL_CONTROLLER_BUTTON_Y: cfg.renderer = next_renderer(cfg.renderer); break;
                case SDL_CONTROLLER_BUTTON_A:
                    if (games[selected].ready()) { launch_idx = selected; running = false; }
                    else notice = "NOT INSTALLED YET - RUN PIPELINE/RECOMP_PIPELINE.PY BUILD";
                    break;
                default: break;
                }
            } else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_LEFT) {
                SDL_Point pt{ ev.button.x, ev.button.y };
                for (int i = 0; i < 2; i++) {
                    if (SDL_PointInRect(&pt, &cards[i])) {
                        if (selected == i && games[i].ready()) { launch_idx = i; running = false; }
                        else {
                            selected = i;
                            if (!games[i].ready()) notice = "NOT INSTALLED YET - RUN PIPELINE/RECOMP_PIPELINE.PY BUILD";
                        }
                    }
                }
                if (SDL_PointInRect(&pt, &btn_fps))  cfg.fps60 = !cfg.fps60;
                if (SDL_PointInRect(&pt, &btn_mlaa)) cfg.skip_mlaa = !cfg.skip_mlaa;
                if (SDL_PointInRect(&pt, &btn_ren))  cfg.renderer = next_renderer(cfg.renderer);
            }
        }

        /* Background: warm obsidian stone */
        SDL_SetRenderDrawColor(ren, 22, 20, 18, 255);
        SDL_RenderClear(ren);

        /* Header */
        draw_text(ren, 60, 34, 3, "ICO & SHADOW OF THE COLOSSUS", { 232, 214, 174, 255 });
        draw_text(ren, 60, 72, 2, "PS3 STATIC RECOMPILATION COLLECTION  (BCUS98259)", { 155, 142, 118, 255 });

        /* Title cards */
        for (int i = 0; i < 2; i++) {
            const bool sel = (i == selected);
            SDL_SetRenderDrawColor(ren, sel ? 48 : 32, sel ? 43 : 30, sel ? 35 : 27, 255);
            SDL_RenderFillRect(ren, &cards[i]);
            SDL_SetRenderDrawColor(ren, sel ? 218 : 80, sel ? 186 : 74, sel ? 118 : 64, 255);
            SDL_RenderDrawRect(ren, &cards[i]);
            if (sel) {
                SDL_Rect inner{ cards[i].x + 2, cards[i].y + 2, cards[i].w - 4, cards[i].h - 4 };
                SDL_RenderDrawRect(ren, &inner);
            }

            const GameStatus& g = games[i];
            draw_text(ren, cards[i].x + 24, cards[i].y + 28, 3, i == 0 ? "ICO" : "SHADOW OF THE", { 244, 232, 202, 255 });
            if (i == 1) {
                draw_text(ren, cards[i].x + 24, cards[i].y + 60, 3, "COLOSSUS", { 244, 232, 202, 255 });
            }
            draw_text(ren, cards[i].x + 24, cards[i].y + 108, 2, g.ready() ? "STATUS: READY TO PLAY" : "STATUS: NOT BUILT YET",
                      g.ready() ? SDL_Color{ 140, 215, 145, 255 } : SDL_Color{ 220, 155, 105, 255 });
            draw_text(ren, cards[i].x + 24, cards[i].y + 150, 2, std::string("BINARY: ") + (g.has_exe ? "OK" : "MISSING"),
                      { 175, 168, 154, 255 });
            draw_text(ren, cards[i].x + 24, cards[i].y + 180, 2, std::string("ELF:    ") + (g.has_elf ? "OK" : "MISSING"),
                      { 175, 168, 154, 255 });
            draw_text(ren, cards[i].x + 24, cards[i].y + 210, 2, std::string("PSARC:  ") + (g.has_psarc ? "OK" : "MISSING"),
                      { 175, 168, 154, 255 });
            draw_text(ren, cards[i].x + 24, cards[i].y + 252, 2, sel ? "[ ENTER / CLICK TO LAUNCH ]" : "CLICK OR ARROW TO SELECT",
                      sel ? SDL_Color{ 230, 198, 128, 255 } : SDL_Color{ 118, 112, 100, 255 });
        }

        /* Settings buttons */
        auto draw_btn = [&](const SDL_Rect& rc, const std::string& label) {
            SDL_SetRenderDrawColor(ren, 38, 35, 31, 255);
            SDL_RenderFillRect(ren, &rc);
            SDL_SetRenderDrawColor(ren, 110, 98, 78, 255);
            SDL_RenderDrawRect(ren, &rc);
            draw_text(ren, rc.x + 14, rc.y + 13, 2, label, { 222, 212, 192, 255 });
        };
        draw_btn(btn_fps,  std::string("[1] 60FPS: ") + (cfg.fps60 ? "ON" : "OFF"));
        draw_btn(btn_mlaa, std::string("[2] SKIP MLAA: ") + (cfg.skip_mlaa ? "ON" : "OFF"));
        draw_btn(btn_ren,  std::string("[3] RSX: ") + cfg.renderer);

        draw_text(ren, 60, 512, 2, notice, { 165, 152, 128, 255 });
        SDL_RenderPresent(ren);
    }

    if (pad) SDL_GameControllerClose(pad);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();

    if (launch_idx >= 0) {
        return launch_game(games[launch_idx], cfg, dry_run);
    }
    return 0;
}
#endif

int main(int argc, char** argv)
{
    char exe_dir_buf[1024] = {0};
    bp_get_exe_dir(exe_dir_buf, sizeof(exe_dir_buf));
    fs::path install_dir = exe_dir_buf[0] ? fs::path(exe_dir_buf) : fs::current_path();

    std::string mode = "gui";
    bool dry_run = false;
    int  override_fps60 = -1;
    int  override_mlaa  = -1;
    std::string override_renderer;

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--status") {
            mode = "status";
        } else if (a == "--ico") {
            mode = "ico";
        } else if (a == "--sotc") {
            mode = "sotc";
        } else if (a == "--dry-run") {
            dry_run = true;
        } else if (a == "--install-dir" && i + 1 < argc) {
            install_dir = fs::path(argv[++i]);
        } else if (a.rfind("--fps60=", 0) == 0) {
            override_fps60 = std::atoi(a.c_str() + 8);
        } else if (a.rfind("--skip-mlaa=", 0) == 0) {
            override_mlaa = std::atoi(a.c_str() + 12);
        } else if (a.rfind("--renderer=", 0) == 0) {
            override_renderer = a.substr(11);
        } else if (a == "-h" || a == "--help") {
            printf("ICO & Shadow of the Colossus Collection Launcher\n"
                   "Usage: %s [options]\n"
                   "  --ico                 Launch ICO directly\n"
                   "  --sotc                Launch Shadow of the Colossus directly\n"
                   "  --status              Print JSON readiness status and exit\n"
                   "  --install-dir <dir>   Override install folder (default: launcher dir)\n"
                   "  --fps60=0|1           Override 60 FPS gameplay flag\n"
                   "  --skip-mlaa=0|1       Override ICO SPU MLAA skip flag\n"
                   "  --renderer=<mode>     auto | vulkan | d3d12 | null\n"
                   "  --dry-run             Validate & print launch command without executing\n",
                   argv[0]);
            return 0;
        }
    }

    LauncherSettings cfg = load_launcher_settings(install_dir);
    if (override_fps60 >= 0) cfg.fps60 = (override_fps60 > 0);
    if (override_mlaa >= 0)  cfg.skip_mlaa = (override_mlaa > 0);
    if (!override_renderer.empty()) cfg.renderer = override_renderer;

    GameStatus games[2] = {
        probe_game(install_dir, "ico"),
        probe_game(install_dir, "sotc")
    };

    if (mode == "status") {
        print_status(install_dir, games[0], games[1], cfg);
        return 0;
    }
    if (mode == "ico") {
        return launch_game(games[0], cfg, dry_run);
    }
    if (mode == "sotc") {
        return launch_game(games[1], cfg, dry_run);
    }

#ifdef BP_LAUNCHER_HAS_SDL2
    return run_gui_launcher(install_dir, games, cfg, dry_run);
#else
    print_status(install_dir, games[0], games[1], cfg);
    printf("Built without SDL2 GUI; pass --ico or --sotc to launch a title.\n");
    return 0;
#endif
}
