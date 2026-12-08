// b3launcher: sets the game up on first run, then picks the display and graphics settings, saves
// them to settings.ini and starts b3port. In the developer tree it lives next to b3port in the build
// folder and finds layout.txt one level up (work/port), as tools/build_port.py and `b3setup install`
// lay them out. In the release bundle it sits above bin/ (b3port, b3setup) and data/ (work/).
//
// Setup screen (shown while the game is not set up: no layout.txt or game library, a library from
// another version, or a game file or prod.keys that moved): the user picks the game file and
// prod.keys (Browse, or drag them onto the window), the launcher checks them with b3setup's own
// code, and Set up runs `b3setup install` (output in work/setup.log; Cancel stops it).
//
//   b3launcher [--layout <layout.txt>] [--play] [files...]
//
// --play starts the game at once with the saved settings (for a desktop shortcut). Files go to the
// setup screen as if dropped on the window (dragging the game file onto b3launcher.exe, "Open with").
//
// The game's output goes to b3port.log next to layout.txt. The launcher hides while the game runs
// and closes when it ends normally; if the game fails, it comes back with the exit code and the log.
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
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
#include "game.hpp"  // b3setup's library: identifies the game file and checks prod.keys
#include "settings.hpp"

namespace fs = std::filesystem;

namespace {

struct Paths {
    fs::path exe_dir, bin_dir, port, game, layout, settings, log, romfs;  // bin_dir: b3port, b3setup, b3game
    fs::path game_file, keys;  // RomFS straight from the game file (layout "romfs-nca" and "keys")
};

struct Display {
    SDL_DisplayID id;
    std::string name;
    SDL_DisplayMode desktop{};
    std::vector<SDL_DisplayMode> modes;  // fullscreen modes, largest first
};

// What the setup screen knows about one picked file.
struct FileCheck {
    enum Status { Empty, Checking, Ok, Bad } status = Empty;
    std::string text;
};
struct Picks {
    FileCheck game, keys;
};

struct Setup {
    char game[2048] = {}, keys[2048] = {};  // the path fields (UTF-8)
    std::string checked_game, checked_keys;  // what the last check was started for
    // The check runs on its own thread; the newest one wins.
    struct Shared {
        std::mutex m;
        uint64_t gen = 0, done = 0;
        Picks result;
    };
    std::shared_ptr<Shared> shared = std::make_shared<Shared>();
    Picks picks;
    // File dialogs answer on another thread.
    std::mutex dialog_m;
    std::optional<std::string> dialog_game, dialog_keys;
    // The running `b3setup install`.
    SDL_Process* proc = nullptr;
#ifdef _WIN32
    HANDLE handle = nullptr;
    HANDLE job = nullptr;  // b3setup and everything it starts (b3recomp, clang): Cancel ends them all
#endif
    Uint64 started = 0, tail_read = 0;
    bool cancelled = false;
    bool paths_only = false;  // running `b3setup layout` (only a file moved), not `install`
    std::string last_line;  // the newest line of setup.log
};

struct State {
    const char* layout_arg = nullptr;
    Paths paths;
    bool needs_setup = false;  // the setup screen instead of the settings
    // What setup has to do: everything (first time), build the game code again (a new version of
    // the port), or only point layout.txt at the game file or prod.keys where they are now.
    enum class SetupKind { First, Rebuild, Paths } setup_kind = SetupKind::First;
    Setup setup;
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
    const char* port_name = "b3port.exe";
#else
    const char* port_name = "b3port";
#endif
    // The release bundle (tools/make_release.py) has the launcher on top, the programs in bin/ and
    // everything setup writes in data/ (work/ of the developer tree). In the developer tree the
    // launcher sits next to b3port in work/port/build, with layout.txt one level up.
    std::error_code ec;
    const bool bundle = fs::is_regular_file(p.exe_dir / "bin" / port_name, ec);
    p.bin_dir = bundle ? p.exe_dir / "bin" : p.exe_dir;
    p.port = p.bin_dir / port_name;
#ifdef _WIN32
    p.game = p.bin_dir / "b3game.dll";  // the recompiled game code, built from the user's dump
#else
    p.game = p.bin_dir / "libb3game.so";
#endif
    p.layout = layout_arg ? fs::absolute(from_u8(layout_arg))
               : bundle   ? p.exe_dir / "data" / "port" / "layout.txt"
                          : (p.exe_dir / ".." / "layout.txt").lexically_normal();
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

fs::path work_dir(const State& st) { return st.paths.layout.parent_path().parent_path(); }  // work/port/layout.txt

// Fills st.problems. Everything except a missing b3port is fixed by setting the game up (again);
// st.setup_kind says how much of it.
void check(State& st) {
    st.problems.clear();
    st.needs_setup = false;
    bool first = false, rebuild = false, moved = false;
    const auto setup_problem = [&](std::string p, bool& kind) {
        st.problems.push_back(std::move(p));
        st.needs_setup = kind = true;
    };
    std::error_code ec;
    if (!fs::exists(st.paths.port, ec))
        st.problems.push_back("b3port is missing next to the launcher: reinstall the port");
    if (!fs::exists(st.paths.game, ec)) {
        setup_problem("the game is not set up yet", first);
    } else {
        // b3game.stamp, written by `b3recomp build`, starts with the ID of the recompiler that built
        // the library. A library from another version of the port has to be rebuilt.
        std::string line;
        if (std::ifstream f{fs::path(st.paths.game).replace_extension(".stamp")}) std::getline(f, line);
        if (line != std::string("recomp ") + B3_RECOMP_ID)
            setup_problem("the game code was built by another version of the port and has to be built again", rebuild);
    }
    if (!fs::exists(st.paths.layout, ec)) {
        if (!st.needs_setup) setup_problem("the game's setup is incomplete (no layout.txt): set it up again", first);
    } else if (!st.paths.game_file.empty()) {
        // The game reads its data straight from the game file, with the key from prod.keys.
        if (!fs::is_regular_file(st.paths.game_file, ec))
            setup_problem("the game file is no longer where it was (moved, renamed or deleted)", moved);
        if (st.paths.keys.empty() || !fs::is_regular_file(st.paths.keys, ec))
            setup_problem("prod.keys is no longer where it was (moved, renamed or deleted)", moved);
    } else if (st.paths.romfs.empty() || !fs::exists(st.paths.romfs, ec))
        setup_problem("the game data (RomFS image) is missing", first);
    // Only a moved file: the game code is still good, so setup only writes a new layout.txt (from
    // the analysis the first setup left in work/analysis).
    st.setup_kind = first || (moved && !fs::is_directory(work_dir(st) / "analysis", ec)) ? State::SetupKind::First
                    : rebuild                                                             ? State::SetupKind::Rebuild
                                                                                          : State::SetupKind::Paths;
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

// ---------------------------------------------------------------- setup screen
fs::path setup_log(const State& st) { return work_dir(st) / "setup.log"; }

// b3setup's messages start in lower case ("this file is an update ..."); show them as sentences.
std::string sentence(std::string s) {
    if (!s.empty()) s[0] = char(std::toupper((unsigned char)s[0]));
    if (!s.empty() && s.back() != '.') s += '.';
    return s;
}

// Checks the picked files with b3setup's code: is the game file the supported build (and if not,
// what it is), does prod.keys have the keys, and do they decrypt this game file.
Picks check_picks(const fs::path& exe_dir, const std::string& game, const std::string& keys) {
    Picks p;
    std::vector<b3s::Manifest> ms;
    try {
        ms = b3s::load_manifests(b3s::find_manifest_dir(exe_dir));
    } catch (const std::exception&) {
    }
    if (ms.empty()) {
        p.game = {FileCheck::Bad, "The list of supported builds (manifests/) is missing: reinstall the port."};
        return p;
    }
    std::optional<b3s::Keys> k;
    if (!keys.empty()) {
        try {
            k = b3s::Keys::load(b3s::upath(keys));
            for (const auto& m : ms) k->check(m.key_generation());
            p.keys = {FileCheck::Ok, "Has the keys this game needs."};
        } catch (const std::exception& e) {
            p.keys = {FileCheck::Bad, sentence(e.what())};
            k.reset();
        }
    }
    if (!game.empty()) {
        try {
            const b3s::GameFile g = b3s::open_game_file(b3s::upath(game), ms, k ? &*k : nullptr);
            p.game = {FileCheck::Ok, std::format("{} [{}] v{}: the supported build.", g.manifest->title(),
                                                 g.manifest->title_id(), g.manifest->version())};
            if (k) {
                try {
                    // Decrypts the Program NCA's header and key area and checks them against its hashes.
                    b3s::Nca nca(*g.file, g.program->offset, g.program->size, *k);
                    p.keys = {FileCheck::Ok, "Works with this game file."};
                } catch (const std::exception& e) {
                    p.keys = {FileCheck::Bad, sentence(e.what())};
                }
            }
        } catch (const std::exception& e) {
            p.game = {FileCheck::Bad, sentence(e.what())};
        }
    }
    return p;
}

// Starts a check when a field changed since the last one.
void recheck(State& st) {
    Setup& su = st.setup;
    if (su.game == su.checked_game && su.keys == su.checked_keys) return;
    su.checked_game = su.game;
    su.checked_keys = su.keys;
    uint64_t gen;
    {
        std::lock_guard lock(su.shared->m);
        gen = ++su.shared->gen;
    }
    std::thread([sh = su.shared, gen, exe = st.paths.exe_dir, g = su.checked_game, k = su.checked_keys] {
        Picks p = check_picks(exe, g, k);
        std::lock_guard lock(sh->m);
        if (sh->gen == gen) sh->result = std::move(p), sh->done = gen;
    }).detach();
}

void set_field(char (&field)[2048], const std::string& value) {
    std::snprintf(field, sizeof field, "%s", value.c_str());
}

// Fills the fields from the last setup (layout.txt) and the usual place of prod.keys.
void prefill(State& st) {
    std::error_code ec;
    if (!st.setup.game[0] && !st.paths.game_file.empty()) set_field(st.setup.game, u8(st.paths.game_file));
    if (!st.setup.keys[0]) {
        if (!st.paths.keys.empty() && fs::is_regular_file(st.paths.keys, ec)) set_field(st.setup.keys, u8(st.paths.keys));
        else if (fs::is_regular_file(b3s::default_keys_path(), ec)) set_field(st.setup.keys, u8(b3s::default_keys_path()));
    }
    recheck(st);
}

void SDLCALL on_game_picked(void* user, const char* const* files, int) {
    if (!files || !files[0]) return;  // cancelled or failed
    Setup& su = static_cast<State*>(user)->setup;
    std::lock_guard lock(su.dialog_m);
    su.dialog_game = files[0];
}

void SDLCALL on_keys_picked(void* user, const char* const* files, int) {
    if (!files || !files[0]) return;
    Setup& su = static_cast<State*>(user)->setup;
    std::lock_guard lock(su.dialog_m);
    su.dialog_keys = files[0];
}

void browse(State& st, SDL_Window* window, bool keys) {
    static const SDL_DialogFileFilter game_filter[] = {{"Nintendo Switch game (NSP)", "nsp"}, {"All files", "*"}};
    static const SDL_DialogFileFilter keys_filter[] = {{"Console keys (prod.keys)", "keys"}, {"All files", "*"}};
    // Start in the folder of what is picked already.
    const std::string current = keys ? st.setup.keys : st.setup.game;
    std::error_code ec;
    std::string start;
    if (!current.empty() && fs::is_directory(from_u8(current.c_str()).parent_path(), ec))
        start = u8(from_u8(current.c_str()).parent_path());
    SDL_ShowOpenFileDialog(keys ? on_keys_picked : on_game_picked, &st, window, keys ? keys_filter : game_filter, 2,
                           start.empty() ? nullptr : start.c_str(), false);
}

// A file dragged onto the window: prod.keys (or any .keys file) goes to the keys, anything else to the game.
void dropped(State& st, const char* file) {
    const fs::path p = from_u8(file);
    std::string ext = u8(p.extension());
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    set_field(ext == ".keys" ? st.setup.keys : st.setup.game, file);
}

void start_setup(State& st) {
    Setup& su = st.setup;
    std::error_code ec;
    fs::create_directories(work_dir(st), ec);
    SDL_IOStream* log = SDL_IOFromFile(u8(setup_log(st)).c_str(), "w");
#ifdef _WIN32
    const std::string exe = u8(st.paths.bin_dir / "b3setup.exe");
#else
    const std::string exe = u8(st.paths.bin_dir / "b3setup");
#endif
    const std::string work = u8(work_dir(st)), runtime = u8(st.paths.bin_dir);
    const std::string analysis = u8(work_dir(st) / "analysis"), port = u8(st.paths.layout.parent_path());
    su.paths_only = st.setup_kind == State::SetupKind::Paths;
    const char* install[] = {exe.c_str(), "install", su.game,           "--keys", su.keys, "--work", work.c_str(),
                             "--runtime", runtime.c_str(), nullptr};
    const char* layout[] = {exe.c_str(), "layout",           su.game, "--keys", su.keys, "--analysis",
                            analysis.c_str(), "--port", port.c_str(), nullptr};
    const char** args = su.paths_only ? layout : install;
    const SDL_PropertiesID p = SDL_CreateProperties();
    SDL_SetPointerProperty(p, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)args);
    SDL_SetStringProperty(p, SDL_PROP_PROCESS_CREATE_WORKING_DIRECTORY_STRING, work.c_str());
    SDL_SetNumberProperty(p, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_NULL);
    if (log) {
        SDL_SetNumberProperty(p, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_REDIRECT);
        SDL_SetPointerProperty(p, SDL_PROP_PROCESS_CREATE_STDOUT_POINTER, log);
        SDL_SetBooleanProperty(p, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
    }
#ifdef _WIN32
    SDL_SetBooleanProperty(p, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);  // no console window
#endif
    su.proc = SDL_CreateProcessWithProperties(p);
    SDL_DestroyProperties(p);
    if (log) SDL_CloseIO(log);
    if (!su.proc) {
        say(st, std::string("Cannot start setup: ") + SDL_GetError(), true);
        return;
    }
#ifdef _WIN32
    // Into a job object that ends every process in it when Cancel is pressed or the launcher
    // closes. Processes b3setup starts join the job by themselves; it starts none in the moment
    // before it is put there (it reads the game file first).
    const auto pid = DWORD(SDL_GetNumberProperty(SDL_GetProcessProperties(su.proc), SDL_PROP_PROCESS_PID_NUMBER, 0));
    su.handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE | PROCESS_SET_QUOTA | PROCESS_TERMINATE,
                            FALSE, pid);
    su.job = CreateJobObjectW(nullptr, nullptr);
    if (su.job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(su.job, JobObjectExtendedLimitInformation, &li, sizeof li) || !su.handle ||
            !AssignProcessToJobObject(su.job, su.handle)) {
            CloseHandle(su.job);
            su.job = nullptr;
        }
    }
#endif
    su.started = SDL_GetTicks();
    su.cancelled = false;
    su.last_line.clear();
    say(st, "", false);
}

// Stops setup and everything it started. Compiled files are kept, so the next Set up goes on
// from there.
void cancel_setup(State& st) {
    Setup& su = st.setup;
    if (!su.proc) return;
    su.cancelled = true;
#ifdef _WIN32
    if (su.job) {
        TerminateJobObject(su.job, 1);
        return;
    }
#endif
    SDL_KillProcess(su.proc, true);  // without a job (or off Windows), only b3setup itself
}

// The last non-empty line of setup.log.
std::string last_log_line(const fs::path& log) {
    std::ifstream f(log, std::ios::binary | std::ios::ate);
    if (!f) return {};
    const std::streamoff size = f.tellg(), n = std::min<std::streamoff>(size, 4096);
    std::string tail(size_t(n), '\0');
    f.seekg(size - n);
    f.read(tail.data(), n);
    size_t end = tail.find_last_not_of("\r\n \t");
    if (end == std::string::npos) return {};
    size_t start = tail.find_last_of("\r\n", end);
    return tail.substr(start == std::string::npos ? 0 : start + 1, end - (start == std::string::npos ? 0 : start + 1) + 1);
}

// Called every frame: picks up dialog results and check results, and notices when setup ends.
void poll_setup(State& st) {
    Setup& su = st.setup;
    {
        std::lock_guard lock(su.dialog_m);
        if (su.dialog_game) set_field(su.game, *su.dialog_game), su.dialog_game.reset();
        if (su.dialog_keys) set_field(su.keys, *su.dialog_keys), su.dialog_keys.reset();
    }
    recheck(st);
    {
        std::lock_guard lock(su.shared->m);
        if (su.shared->done == su.shared->gen) su.picks = su.shared->result;
        else {
            if (su.game[0]) su.picks.game = {FileCheck::Checking, "Checking..."};
            if (su.keys[0]) su.picks.keys = {FileCheck::Checking, "Checking..."};
        }
        if (!su.game[0]) su.picks.game = {};
        if (!su.keys[0]) su.picks.keys = {};
    }
    if (!su.proc) {
        // A moved file that is put back: the setup screen goes away by itself.
        if (SDL_GetTicks() - su.tail_read > 1000) {
            su.tail_read = SDL_GetTicks();
            check(st);
            if (!st.needs_setup) say(st, "The game files are back in place. Ready to play.", false);
        }
        return;
    }
    if (SDL_GetTicks() - su.tail_read > 300) {
        su.tail_read = SDL_GetTicks();
        su.last_line = last_log_line(setup_log(st));
    }
    int code = 0;
    if (!SDL_WaitProcess(su.proc, false, &code)) return;
    SDL_DestroyProcess(su.proc);
    su.proc = nullptr;
#ifdef _WIN32
    if (su.handle) {
        DWORD rc = 0;
        if (GetExitCodeProcess(su.handle, &rc)) code = int(rc);
        CloseHandle(su.handle);
        su.handle = nullptr;
    }
    if (su.job) {
        CloseHandle(su.job);  // ends anything b3setup left running
        su.job = nullptr;
    }
#endif
    find_paths(st, st.layout_arg);
    check(st);
    const unsigned secs = unsigned((SDL_GetTicks() - su.started) / 1000);
    if (su.cancelled)
        say(st, "Setup cancelled. Set up again to go on: the game code compiled so far is kept.", false);
    else if (code == 0 && !st.needs_setup && su.paths_only)
        say(st, "The port now reads the game from its new place. Ready to play.", false);
    else if (code == 0 && !st.needs_setup)
        say(st, std::format("Setup finished in {}:{:02}. Ready to play.", secs / 60, secs % 60), false);
    else if (code == 3)
        say(st, "Setup stopped: a problem with prod.keys. Details are in setup.log.", true);
    else
        say(st, std::format("Setup failed (exit code {}). Details are in setup.log.", code), true);
}

void file_row(const char* label, float label_w, char (&field)[2048], const FileCheck& c, bool busy,
              const std::function<void()>& on_browse) {
    ImGui::PushID(label);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(label_w);
    const float browse_w = ImGui::CalcTextSize("Browse...").x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - browse_w - ImGui::GetStyle().ItemSpacing.x);
    ImGui::BeginDisabled(busy);
    ImGui::InputText("##path", field, sizeof field);
    ImGui::SameLine();
    if (ImGui::Button("Browse...")) on_browse();
    ImGui::EndDisabled();
    if (c.status != FileCheck::Empty) {
        ImGui::SetCursorPosX(label_w);
        const ImVec4 color = c.status == FileCheck::Ok    ? ImVec4{0.5f, 0.85f, 0.5f, 1}
                             : c.status == FileCheck::Bad ? ImVec4{1.0f, 0.45f, 0.4f, 1}
                                                          : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
        ImGui::PushStyleColor(ImGuiCol_Text, color);
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted(c.text.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    ImGui::PopID();
}

void draw_setup(State& st, SDL_Window* window) {
    Setup& su = st.setup;
    const bool busy = su.proc != nullptr;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin("setup", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    const float label_w = ImGui::CalcTextSize("prod.keys").x + ImGui::GetStyle().ItemSpacing.x * 3;

    switch (st.setup_kind) {
    case State::SetupKind::First:
        heading("Set up the game");
        help("This port contains no game. Select your own dump of Bayonetta 3 (the base game, version 1.0.0, as "
             "an NSP file) and the prod.keys of your own console. Setup checks them, then builds the game code on "
             "this PC; that takes several minutes. Both files have to stay where they are: the game reads its data "
             "from the game file while you play.");
        break;
    case State::SetupKind::Rebuild:
        heading("Update the game code");
        help("This version of the port builds the game code differently, so it has to be built again from your "
             "game file; that takes several minutes. The files below are the ones from the last setup.");
        break;
    case State::SetupKind::Paths:
        heading("Find the game files");
        help("The game reads its data from the game file and prod.keys, and one of them is no longer where it "
             "was. Put it back, or select where it is now: Set up then only updates where the port looks for it, "
             "which takes a few seconds.");
        break;
    }
    ImGui::Spacing();
    file_row("Game file", label_w, su.game, su.picks.game, busy, [&] { browse(st, window, false); });
    ImGui::Spacing();
    file_row("prod.keys", label_w, su.keys, su.picks.keys, busy, [&] { browse(st, window, true); });
    ImGui::Spacing();
    help("You can also drag the files onto this window.");

    // Bottom bar: why setup is needed, status, then the buttons.
    const ImGuiStyle& style = ImGui::GetStyle();
    const float button_h = ImGui::GetFrameHeight() * 1.6f;
    const int lines = int(st.problems.size()) + (st.message.empty() ? 0 : 1) + (busy ? 2 : 0) + 1;
    const float bar_h = button_h + lines * ImGui::GetTextLineHeightWithSpacing() + style.ItemSpacing.y * 4 +
                        style.SeparatorSize;
    ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY() + style.ItemSpacing.y, ImGui::GetWindowHeight() - bar_h -
                                                                                     style.WindowPadding.y));
    ImGui::Separator();
    for (const std::string& p : st.problems) ImGui::TextDisabled("%s", sentence(p).c_str());
    if (!st.message.empty())
        ImGui::TextColored(st.message_error ? ImVec4{1.0f, 0.45f, 0.4f, 1} : ImVec4{0.5f, 0.85f, 0.5f, 1}, "%s",
                           st.message.c_str());
    if (busy) {
        const unsigned secs = unsigned((SDL_GetTicks() - su.started) / 1000);
        ImGui::Text("Setting up... %u:%02u", secs / 60, secs % 60);
        ImGui::PushStyleColor(ImGuiCol_Text, style.Colors[ImGuiCol_TextDisabled]);
        ImGui::TextUnformatted(su.last_line.empty() ? " " : su.last_line.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::PushStyleColor(ImGuiCol_Text, style.Colors[ImGuiCol_TextDisabled]);
    ImGui::Text("Setup log: %s", u8(setup_log(st)).c_str());
    ImGui::PopStyleColor();

    const float w = ImGui::GetContentRegionAvail().x;
    const bool ready = su.picks.game.status == FileCheck::Ok && su.picks.keys.status == FileCheck::Ok;
    if (busy) {
        ImGui::BeginDisabled(su.cancelled);
        if (ImGui::Button(su.cancelled ? "Cancelling..." : "Cancel", {w * 0.75f, button_h})) cancel_setup(st);
        ImGui::EndDisabled();
    } else {
        ImGui::BeginDisabled(!ready || std::any_of(st.problems.begin(), st.problems.end(), [](const std::string& p) {
                                 return p.rfind("b3port is missing", 0) == 0;
                             }));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4{0.20f, 0.45f, 0.75f, 1});
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4{0.26f, 0.53f, 0.86f, 1});
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4{0.16f, 0.38f, 0.66f, 1});
        if (ImGui::Button("Set up", {w * 0.75f, button_h})) start_setup(st);
        ImGui::PopStyleColor(3);
        ImGui::EndDisabled();
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!fs::exists(setup_log(st)));
    if (ImGui::Button("Log", {-FLT_MIN, button_h})) SDL_OpenURL(("file:///" + u8(setup_log(st))).c_str());
    ImGui::EndDisabled();
    ImGui::End();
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
    // The settings scroll above a bottom bar that always stays in view (status and Play).
    const ImGuiStyle& style = ImGui::GetStyle();
    const float button_h = ImGui::GetFrameHeight() * 1.6f;
    const int lines = int(st.problems.size()) + (st.message.empty() ? 0 : 1) + 1;
    const float bar_h = button_h + lines * ImGui::GetTextLineHeightWithSpacing() + style.ItemSpacing.y * 3 +
                        style.SeparatorSize;
    ImGui::BeginChild("settings", {0, -bar_h});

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

    row("Asynchronous shaders");
    ImGui::Checkbox("##async", &s.async_shaders);
    help("On: the game never waits for a shader that is still being compiled, so there is no stutter (and "
         "no sound drifting ahead of cutscenes) when something is drawn for the first time. Such an effect "
         "or object may be missing for a moment instead. Compiled shaders are kept, so this only matters "
         "the first time. Off: wait for every shader.");

    row("Frame rate limit");
    const auto fps_text = [](int l) { return l <= 0 ? std::string("Unlimited") : std::to_string(l) + " fps"; };
    combo("##fps", fps_text(s.frame_rate_limit), int(std::size(b3::kFrameRateLimits)),
          [&](int i) { return fps_text(b3::kFrameRateLimits[i]); },
          [&](int i) { return b3::kFrameRateLimits[i] == s.frame_rate_limit; },
          [&](int i) { s.frame_rate_limit = b3::kFrameRateLimits[i]; });
    help("The most frames a second the game shows; your monitor's refresh rate also limits it. The game "
         "runs at the same speed at any frame rate, also when the frame rate drops (down to 15 fps). "
         "60 fps is the Switch's. Movies and screens the game itself runs at 30 fps stay at 30.");

    heading("Troubleshooting");
    row("Logging");
    ImGui::Checkbox("##logging", &s.logging);
    help("Writes what the game and its graphics do to b3port.log and gpu\\log\\eden_log.txt in the data "
         "folder, for finding problems. Writing logs can cause small stutters, so leave it off for playing. "
         "Off, a crash still writes its message and the last lines before it to b3port.log.");

    ImGui::EndChild();

    // Bottom bar: status, then the buttons.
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
    bool play_now = false;
    std::vector<std::string> files;  // UTF-8 (SDL_main converts the command line)
    for (int i = 1; i < argc; i++) {
        if (!std::strcmp(argv[i], "--layout") && i + 1 < argc) st.layout_arg = argv[++i];
        else if (!std::strcmp(argv[i], "--play")) play_now = true;
        else if (argv[i][0] != '-') files.push_back(argv[i]);
    }

    SDL_SetHint(SDL_HINT_APP_NAME, "b3launcher");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "b3launcher", SDL_GetError(), nullptr);
        return 1;
    }
    find_paths(st, st.layout_arg);
    b3::load_settings(st.paths.settings, st.s);
    find_displays(st);
    if (!st.displays.empty()) st.s.display = std::min<int>(st.s.display, int(st.displays.size()) - 1);
    check(st);

    const float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay()) > 0
                            ? SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay())
                            : 1.0f;
    SDL_Window* window = SDL_CreateWindow("b3port launcher", int(620 * scale), int(700 * scale),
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
    if (st.needs_setup) {
        for (const std::string& f : files) dropped(st, f.c_str());
        prefill(st);
    }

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
            if (e.type == SDL_EVENT_DROP_FILE && st.needs_setup && !st.setup.proc && e.drop.data) dropped(st, e.drop.data);
        }
        if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) {
            SDL_WaitEventTimeout(nullptr, 100);
            continue;
        }
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        bool play = false;
        if (st.needs_setup) {
            poll_setup(st);
            if (st.needs_setup) draw_setup(st, window);
            else play = draw(st);
        } else {
            play = draw(st);
        }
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
    cancel_setup(st);  // closing the window during setup stops it (and everything it started)

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
