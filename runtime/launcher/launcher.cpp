// b3launcher: picks the display and graphics settings, saves them to settings.ini and starts
// b3port. It lives next to b3port in the build folder and finds layout.txt one level up
// (work/port), as tools/build_port.py lays them out.
//
//   b3launcher [--layout <layout.txt>] [--play]
//
// --play starts the game at once with the saved settings (for a desktop shortcut).
//
// The game's output goes to b3port.log next to layout.txt. The launcher hides while the game runs
// and closes when it ends normally; if the game fails, it comes back with the exit code and the log.
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "b3_build_id.h"
#include "settings.hpp"

namespace fs = std::filesystem;

namespace {

struct Paths {
    fs::path exe_dir, port, game, layout, settings, log, romfs;
    fs::path game_file, keys;  // RomFS straight from the game file (layout "romfs-nca" and "keys")
};

struct Display {
    SDL_DisplayID id;
    std::string name;
    SDL_DisplayMode desktop{};
    std::vector<SDL_DisplayMode> modes;  // fullscreen modes, largest first
};

struct State {
    Paths paths;
    b3::Settings s;
    std::vector<Display> displays;
    std::vector<std::string> problems;  // reasons the game cannot start
    std::string message;  // last result (saved, game exit code ...)
    bool message_error = false;
    SDL_Process* game = nullptr;
#ifdef _WIN32
    HANDLE game_handle = nullptr;  // SDL reports 0 for every background process; this gives the real code
#endif
};

std::string u8(const fs::path& p) {
    const std::u8string s = p.u8string();
    return {s.begin(), s.end()};
}

fs::path from_u8(const char* s) { return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s))); }

void find_paths(State& st, const char* layout_arg) {
    Paths& p = st.paths;
    p.exe_dir = from_u8(SDL_GetBasePath());
#ifdef _WIN32
    p.port = p.exe_dir / "b3port.exe";
    p.game = p.exe_dir / "b3game.dll";  // the recompiled game code, built from the user's dump
#else
    p.port = p.exe_dir / "b3port";
    p.game = p.exe_dir / "libb3game.so";
#endif
    p.layout = layout_arg ? fs::absolute(from_u8(layout_arg)) : (p.exe_dir / ".." / "layout.txt").lexically_normal();
    p.settings = b3::settings_path_for(p.layout);
    p.log = p.layout.parent_path() / "b3port.log";
    p.romfs.clear();
    p.game_file.clear();
    p.keys.clear();
    if (std::ifstream f{p.layout}) {
        std::string line;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("romfs ", 0) == 0) p.romfs = from_u8(line.substr(6).c_str());
            else if (line.rfind("game ", 0) == 0) p.game = from_u8(line.substr(5).c_str());
            else if (line.rfind("keys ", 0) == 0) p.keys = from_u8(line.substr(5).c_str());
            else if (line.rfind("romfs-nca ", 0) == 0) {
                // romfs-nca <offset> <size> <game file>
                size_t a = line.find(' ', 10), b = a == std::string::npos ? a : line.find(' ', a + 1);
                if (b != std::string::npos) p.game_file = from_u8(line.substr(b + 1).c_str());
            }
        }
    }
}

void check(State& st) {
    st.problems.clear();
    std::error_code ec;
    if (!fs::exists(st.paths.port, ec))
        st.problems.push_back("b3port is missing next to the launcher (run tools/build_port.py)");
    if (!fs::exists(st.paths.game, ec)) {
        st.problems.push_back("the game library is missing: " + u8(st.paths.game) + " (run tools/build_port.py)");
    } else {
        // b3game.stamp, written by `b3recomp build`, starts with the ID of the recompiler that built
        // the library. A library from another version of the port has to be rebuilt.
        std::string first;
        if (std::ifstream f{fs::path(st.paths.game).replace_extension(".stamp")}) std::getline(f, first);
        if (first != std::string("recomp ") + B3_RECOMP_ID)
            st.problems.push_back("the game library was built by another version of the port and has to be rebuilt "
                                  "(run tools/build_port.py)");
    }
    if (!fs::exists(st.paths.layout, ec))
        st.problems.push_back("layout.txt is missing: " + u8(st.paths.layout) + " (run tools/build_port.py)");
    else if (!st.paths.game_file.empty()) {
        // The game reads its data straight from the game file, with the key from prod.keys.
        if (!fs::is_regular_file(st.paths.game_file, ec))
            st.problems.push_back("the game file is missing: " + u8(st.paths.game_file) +
                                  " (moved or deleted? put it back, or run setup again with its new place)");
        if (st.paths.keys.empty() || !fs::is_regular_file(st.paths.keys, ec))
            st.problems.push_back("prod.keys is missing: " + u8(st.paths.keys) +
                                  " (moved or deleted? put it back, or run setup again with its new place)");
    } else if (st.paths.romfs.empty() || !fs::exists(st.paths.romfs, ec))
        st.problems.push_back("RomFS image not found (run: b3setup extract <game.nsp> --romfs-image)");
}

void find_displays(State& st) {
    st.displays.clear();
    int n = 0;
    SDL_DisplayID* ids = SDL_GetDisplays(&n);
    for (int i = 0; i < n; i++) {
        Display d{ids[i]};
        const char* name = SDL_GetDisplayName(ids[i]);
        d.name = std::to_string(i + 1) + ": " + (name ? name : "Display");
        if (const SDL_DisplayMode* m = SDL_GetDesktopDisplayMode(ids[i])) d.desktop = *m;
        int count = 0;
        if (SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(ids[i], &count)) {
            for (int k = 0; k < count; k++) {
                const SDL_DisplayMode& m = *modes[k];
                // The same size and rate may come in several pixel formats or densities.
                const bool dup = std::any_of(d.modes.begin(), d.modes.end(), [&](const SDL_DisplayMode& o) {
                    return o.w == m.w && o.h == m.h && o.refresh_rate == m.refresh_rate;
                });
                if (!dup) d.modes.push_back(m);
            }
            SDL_free(modes);
        }
        st.displays.push_back(std::move(d));
    }
    SDL_free(ids);
}

std::string mode_text(int w, int h, float hz) {
    char t[64];
    std::snprintf(t, sizeof t, "%d x %d @ %.4g Hz", w, h, hz);
    return t;
}

std::string scale_text(float scale) {
    char t[64];
    std::snprintf(t, sizeof t, "%gx  (%d x %d)%s", scale, int(b3::kNativeWidth * scale), int(b3::kNativeHeight * scale),
                  scale == 1.0f ? "  native" : "");
    return t;
}

// The window covers the screen at the desktop's mode; the label says which.
const Display* current_display(const State& st) {
    if (st.displays.empty()) return nullptr;
    return &st.displays[std::min<size_t>(st.s.display, st.displays.size() - 1)];
}

void say(State& st, std::string text, bool error) {
    st.message = std::move(text);
    st.message_error = error;
}

bool start_game(State& st) {
    if (!b3::save_settings(st.paths.settings, st.s)) {
        say(st, "Cannot write " + u8(st.paths.settings), true);
        return false;
    }
    SDL_IOStream* log = SDL_IOFromFile(u8(st.paths.log).c_str(), "w");
    const std::string port = u8(st.paths.port), layout = u8(st.paths.layout), settings = u8(st.paths.settings);
    const char* args[] = {port.c_str(), layout.c_str(), "--settings", settings.c_str(), nullptr};
    const std::string dir = u8(st.paths.layout.parent_path());
    const SDL_PropertiesID p = SDL_CreateProperties();
    SDL_SetPointerProperty(p, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)args);
    SDL_SetStringProperty(p, SDL_PROP_PROCESS_CREATE_WORKING_DIRECTORY_STRING, dir.c_str());
    SDL_SetNumberProperty(p, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_NULL);
    if (log) {
        SDL_SetNumberProperty(p, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_REDIRECT);
        SDL_SetPointerProperty(p, SDL_PROP_PROCESS_CREATE_STDOUT_POINTER, log);
        SDL_SetBooleanProperty(p, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
    }
#ifdef _WIN32
    // Background: b3port is a console program, and this keeps Windows from opening a console for it.
    SDL_SetBooleanProperty(p, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
#endif
    st.game = SDL_CreateProcessWithProperties(p);
    SDL_DestroyProperties(p);
    if (log) SDL_CloseIO(log);  // the game holds its own handle now
    if (!st.game) {
        say(st, std::string("Cannot start the game: ") + SDL_GetError(), true);
        return false;
    }
#ifdef _WIN32
    const auto pid = DWORD(SDL_GetNumberProperty(SDL_GetProcessProperties(st.game), SDL_PROP_PROCESS_PID_NUMBER, 0));
    st.game_handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
#endif
    return true;
}

bool combo(const char* label, const std::string& preview, int count, const std::function<std::string(int)>& text,
           const std::function<bool(int)>& selected, const std::function<void(int)>& pick) {
    bool changed = false;
    if (ImGui::BeginCombo(label, preview.c_str())) {
        for (int i = 0; i < count; i++) {
            const bool sel = selected(i);
            if (ImGui::Selectable(text(i).c_str(), sel)) pick(i), changed = true;
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    return changed;
}

void heading(const char* text) {
    ImGui::Spacing();
    ImGui::SeparatorText(text);
}

void help(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

// Returns true when Play was pressed.
bool draw(State& st) {
    b3::Settings& s = st.s;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin("launcher", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    const float label_w = ImGui::CalcTextSize("Render resolution").x + ImGui::GetStyle().ItemSpacing.x * 3;
    const auto row = [&](const char* label) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label);
        ImGui::SameLine(label_w);
        ImGui::SetNextItemWidth(-FLT_MIN);
    };

    heading("Display");
    row("Display mode");
    {
        int mode = int(s.display_mode);
        ImGui::RadioButton("Windowed", &mode, int(b3::DisplayMode::Windowed));
        ImGui::SameLine();
        ImGui::RadioButton("Borderless window", &mode, int(b3::DisplayMode::Borderless));
        ImGui::SameLine();
        ImGui::RadioButton("Fullscreen", &mode, int(b3::DisplayMode::Fullscreen));
        s.display_mode = b3::DisplayMode(mode);
    }
    const Display* disp = current_display(st);
    if (st.displays.size() > 1) {
        row("Monitor");
        combo("##monitor", disp->name, int(st.displays.size()), [&](int i) { return st.displays[i].name; },
              [&](int i) { return i == s.display; }, [&](int i) { s.display = i; });
        disp = current_display(st);
    }

    if (s.display_mode == b3::DisplayMode::Windowed) {
        static constexpr int sizes[][2] = {{1280, 720}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3840, 2160}};
        row("Window size");
        char preview[48];
        std::snprintf(preview, sizeof preview, "%d x %d", s.window_width, s.window_height);
        combo("##size", preview, int(std::size(sizes)),
              [&](int i) { return std::to_string(sizes[i][0]) + " x " + std::to_string(sizes[i][1]); },
              [&](int i) { return sizes[i][0] == s.window_width && sizes[i][1] == s.window_height; },
              [&](int i) { s.window_width = sizes[i][0], s.window_height = sizes[i][1]; });
        row("Custom");
        int wh[2] = {s.window_width, s.window_height};
        if (ImGui::InputInt2("##custom", wh)) {
            s.window_width = std::clamp(wh[0], 320, 16384);
            s.window_height = std::clamp(wh[1], 180, 16384);
        }
        help("The window can also be resized while playing. F11 or Alt+Enter switches to borderless fullscreen.");
    } else if (s.display_mode == b3::DisplayMode::Borderless) {
        help(disp && disp->desktop.w
                 ? ("A window covering the whole screen at the desktop resolution, " +
                    mode_text(disp->desktop.w, disp->desktop.h, disp->desktop.refresh_rate) +
                    ". Switching to other windows is quick.")
                       .c_str()
                 : "A window covering the whole screen at the desktop resolution.");
    } else {
        row("Resolution");
        const bool desktop = s.fullscreen_width == 0 || s.fullscreen_height == 0;
        std::string preview = desktop ? "Desktop" : mode_text(s.fullscreen_width, s.fullscreen_height, s.fullscreen_refresh);
        if (desktop && disp && disp->desktop.w)
            preview += "  (" + mode_text(disp->desktop.w, disp->desktop.h, disp->desktop.refresh_rate) + ")";
        const int n = disp ? int(disp->modes.size()) : 0;
        combo("##fsmode", preview, n + 1,
              [&](int i) { return i == 0 ? std::string("Desktop") : mode_text(disp->modes[i - 1].w, disp->modes[i - 1].h,
                                                                              disp->modes[i - 1].refresh_rate); },
              [&](int i) {
                  if (i == 0) return desktop;
                  const SDL_DisplayMode& m = disp->modes[i - 1];
                  return m.w == s.fullscreen_width && m.h == s.fullscreen_height && m.refresh_rate == s.fullscreen_refresh;
              },
              [&](int i) {
                  if (i == 0) s.fullscreen_width = s.fullscreen_height = 0, s.fullscreen_refresh = 0;
                  else {
                      const SDL_DisplayMode& m = disp->modes[i - 1];
                      s.fullscreen_width = m.w, s.fullscreen_height = m.h, s.fullscreen_refresh = m.refresh_rate;
                  }
              });
        help("Exclusive fullscreen: the monitor switches to this mode while the game has the focus. "
             "F11 or Alt+Enter switches to a window.");
    }

    heading("Graphics");
    row("Render resolution");
    combo("##scale", scale_text(s.resolution_scale), int(std::size(b3::kResolutionScales)),
          [](int i) { return scale_text(b3::kResolutionScales[i]); },
          [&](int i) { return b3::kResolutionScales[i] == s.resolution_scale; },
          [&](int i) { s.resolution_scale = b3::kResolutionScales[i]; });
    help("Multiplies the resolution the game renders at (sizes shown for the docked 1920 x 1080 output). "
         "Higher looks sharper but needs more GPU time and memory; 3x and 4x need a fast GPU. "
         "Below 1x is faster and blurrier.");

    row("Anti-aliasing");
    static constexpr const char* aa_names[] = {"Off", "FXAA", "SMAA"};
    combo("##aa", aa_names[int(s.anti_aliasing)], int(std::size(aa_names)),
          [](int i) { return std::string(aa_names[i]); }, [&](int i) { return int(s.anti_aliasing) == i; },
          [&](int i) { s.anti_aliasing = b3::AntiAliasing(i); });
    help("Smooths jagged edges in the finished image. FXAA is the cheapest but softens the whole picture a "
         "little; SMAA keeps more detail for a little more GPU time.");

    row("Scaling filter");
    static constexpr const char* filter_names[] = {"Area (recommended)", "Bilinear", "Bicubic",
                                                   "Lanczos",            "AMD FSR", "Nearest neighbour"};
    static_assert(std::size(filter_names) == std::size(b3::kScalingFilters));
    combo("##filter", filter_names[int(s.scaling_filter)], int(std::size(filter_names)),
          [](int i) { return std::string(filter_names[i]); }, [&](int i) { return int(s.scaling_filter) == i; },
          [&](int i) { s.scaling_filter = b3::kScalingFilters[i]; });
    help("How the image is fitted to the window. Area averages pixels when the render resolution is larger "
         "than the window, which turns a high render resolution into supersampling, and stays sharp when "
         "enlarging. FSR only helps when enlarging; nearest neighbour gives hard pixel edges.");

    // Bottom bar: status, then the buttons.
    const ImGuiStyle& style = ImGui::GetStyle();
    const float button_h = ImGui::GetFrameHeight() * 1.6f;
    const int lines = int(st.problems.size()) + (st.message.empty() ? 0 : 1) + 1;
    const float bar_h = button_h + lines * ImGui::GetTextLineHeightWithSpacing() + style.ItemSpacing.y * 4 +
                        style.SeparatorSize;
    ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY() + style.ItemSpacing.y, ImGui::GetWindowHeight() - bar_h -
                                                                                     style.WindowPadding.y));
    ImGui::Separator();
    for (const std::string& p : st.problems) ImGui::TextColored({1.0f, 0.45f, 0.4f, 1}, "%s", p.c_str());
    if (!st.message.empty())
        ImGui::TextColored(st.message_error ? ImVec4{1.0f, 0.45f, 0.4f, 1} : ImVec4{0.5f, 0.85f, 0.5f, 1}, "%s",
                           st.message.c_str());
    ImGui::PushStyleColor(ImGuiCol_Text, style.Colors[ImGuiCol_TextDisabled]);
    ImGui::Text("Settings: %s", u8(st.paths.settings).c_str());
    ImGui::PopStyleColor();

    bool play = false;
    const float w = ImGui::GetContentRegionAvail().x;
    ImGui::BeginDisabled(!st.problems.empty());
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4{0.20f, 0.45f, 0.75f, 1});
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4{0.26f, 0.53f, 0.86f, 1});
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4{0.16f, 0.38f, 0.66f, 1});
    play = ImGui::Button("Play", {w * 0.5f, button_h});
    ImGui::PopStyleColor(3);
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Save", {(w * 0.5f - style.ItemSpacing.x * 2) / 3, button_h})) {
        if (b3::save_settings(st.paths.settings, s)) say(st, "Settings saved.", false);
        else say(st, "Cannot write " + u8(st.paths.settings), true);
    }
    ImGui::SameLine();
    if (ImGui::Button("Defaults", {(w * 0.5f - style.ItemSpacing.x * 2) / 3, button_h})) {
        s = b3::Settings{};
        say(st, "Default settings restored (not saved yet).", false);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!fs::exists(st.paths.log));
    if (ImGui::Button("Log", {-FLT_MIN, button_h}))
        SDL_OpenURL(("file:///" + u8(st.paths.log)).c_str());
    ImGui::EndDisabled();
    ImGui::End();
    return play;
}

void load_font(float scale) {
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    const float size = 17.0f;
#ifdef _WIN32
    const char* candidates[] = {"C:/Windows/Fonts/segoeui.ttf"};
#else
    const char* candidates[] = {"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                                "/usr/share/fonts/TTF/DejaVuSans.ttf",
                                "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf"};
#endif
    bool loaded = false;
    for (const char* c : candidates)
        if (fs::exists(c) && io.Fonts->AddFontFromFileTTF(c, size)) {
            loaded = true;
            break;
        }
    if (!loaded) io.Fonts->AddFontDefault();
    ImGuiStyle& style = ImGui::GetStyle();
    style.FontSizeBase = size;
    style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;
}

void apply_style() {
    ImGui::StyleColorsDark();
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowPadding = {18, 14};
    s.FramePadding = {9, 5};
    s.ItemSpacing = {10, 8};
    s.FrameRounding = 4;
    s.GrabRounding = 4;
    s.PopupRounding = 4;
    s.WindowRounding = 0;
    s.SeparatorTextBorderSize = 2;
}

}  // namespace

int main(int argc, char** argv) {
    State st;
    const char* layout_arg = nullptr;
    bool play_now = false;
    for (int i = 1; i < argc; i++) {
        if (!std::strcmp(argv[i], "--layout") && i + 1 < argc) layout_arg = argv[++i];
        else if (!std::strcmp(argv[i], "--play")) play_now = true;
    }

    SDL_SetHint(SDL_HINT_APP_NAME, "b3launcher");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "b3launcher", SDL_GetError(), nullptr);
        return 1;
    }
    find_paths(st, layout_arg);
    b3::load_settings(st.paths.settings, st.s);
    find_displays(st);
    if (!st.displays.empty()) st.s.display = std::min<int>(st.s.display, int(st.displays.size()) - 1);
    check(st);

    const float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay()) > 0
                            ? SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay())
                            : 1.0f;
    SDL_Window* window = SDL_CreateWindow("b3port launcher", int(620 * scale), int(620 * scale),
                                          SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY |
                                              (play_now && st.problems.empty() ? SDL_WINDOW_HIDDEN : 0));
    SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, nullptr) : nullptr;
    if (!renderer) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "b3launcher", SDL_GetError(), nullptr);
        return 1;
    }
    SDL_SetRenderVSync(renderer, 1);
    SDL_SetWindowMinimumSize(window, int(480 * scale), int(360 * scale));

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    apply_style();
    load_font(scale);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    if (play_now && st.problems.empty() && !start_game(st)) SDL_ShowWindow(window);
    bool quit = false;
    while (!quit) {
        if (st.game) {
            // The game is running: stay out of the way until it ends.
            int code = 0;
            if (SDL_WaitProcess(st.game, false, &code)) {
                SDL_DestroyProcess(st.game);
                st.game = nullptr;
#ifdef _WIN32
                if (st.game_handle) {
                    DWORD rc = 0;
                    if (GetExitCodeProcess(st.game_handle, &rc)) code = int(rc);
                    CloseHandle(st.game_handle);
                    st.game_handle = nullptr;
                }
#endif
                if (code == 0) break;
                char t[160];
                std::snprintf(t, sizeof t, "The game stopped with exit code %d (0x%X). Details are in b3port.log.", code,
                              unsigned(code));
                say(st, t, true);
                SDL_ShowWindow(window);
                SDL_RaiseWindow(window);
            } else {
                SDL_Event e;
                SDL_WaitEventTimeout(&e, 250);
                continue;
            }
        }
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) quit = true;
            if (e.type == SDL_EVENT_DISPLAY_ADDED || e.type == SDL_EVENT_DISPLAY_REMOVED ||
                e.type == SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED)
                find_displays(st);
        }
        if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) {
            SDL_WaitEventTimeout(nullptr, 100);
            continue;
        }
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        const bool play = draw(st);
        ImGui::Render();
        SDL_SetRenderDrawColor(renderer, 30, 30, 34, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);
        if (play) {
            check(st);
            if (st.problems.empty() && start_game(st)) {
                say(st, "", false);
                SDL_HideWindow(window);
            }
        }
    }

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
