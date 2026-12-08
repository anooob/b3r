#pragma once
#include <cstdarg>
#include <cstdint>
#include <filesystem>
#include <string>

#include "b3cpu.h"
#include "settings.hpp"

namespace rt {

// Logging. The environment variable B3_TRACE=1 logs kernel and IPC calls; B3_TRACE=2 adds guest backtraces.
extern bool g_trace, g_trace_bt;
std::string backtrace(CPU* c);
void log(const char* fmt, ...);
// Logging is off until log_set_enabled(true) (the logging setting, or a debugging variable such as
// B3_LOG=1). Off, lines are only kept in memory: the last few are written with a fatal error, or by
// log_dump_recent() when start-up fails. Lines logged before the decision are written once it is on.
void log_set_enabled(bool on);
bool log_enabled();
void log_dump_recent();
[[noreturn]] void fatal(CPU* c, const char* fmt, ...);
void dump_cpu(CPU* c);

// Function lookup across all recompiled modules. load_game() loads the game library (the
// recompiled code, b3game.dll / libb3game.so) and must succeed before init_dispatch().
bool load_game(const std::filesystem::path& lib);
void init_dispatch();

// The one local user account (am, acc).
constexpr uint64_t kUserIdLo = 0x0123456789ABCDEFull, kUserIdHi = 0x0FEDCBA987654321ull;

b3_fn lookup(uint64_t addr);
// Makes calls through the function table (indirect calls, rt_dispatch) to addr go to fn instead.
void replace_function(uint64_t addr, b3_fn fn);
// The guest's system tick (19.2 MHz), as GetSystemTick and CNTPCT_EL0 read it.
uint64_t system_tick();
std::string describe(uint64_t addr);  // "main+0x1234"

void install_crash_handler();

// Paths from layout.txt: where the RomFS comes from and a folder for save data etc.
struct Config {
    std::string romfs;     // romfs.bin (decrypted image), or:
    std::string romfs_game;                          // the user's game file (NSP), read and decrypted directly
    uint64_t romfs_nca_offset = 0, romfs_nca_size = 0;  // its Program NCA
    std::string keys;                                // prod.keys, for the NCA's key
    std::string data_dir;  // writable: save/, sdcard/, gpu/
    std::string game_lib;  // recompiled game code; default: b3game.dll / libb3game.so next to b3port
    uint64_t program_id = 0;
    b3::Settings settings;  // settings.ini (display mode, render resolution)
};
Config& config();

}  // namespace rt
