// b3recomp build: compiles generated code into the game library (see build.cpp).
#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace b3 {

struct BuildOptions {
    std::filesystem::path gen_dir, out_lib, runtime_lib, toolchain, include_dir, obj_dir, self_dir;
    std::vector<std::string> defines;
    int opt = 2;
    unsigned jobs = 0;  // 0: from cores and free memory
};

int cmd_build(const BuildOptions& o);

// Build stamps. `b3recomp gen` writes kGenStamp into each module's output folder: the recompiler
// build ID (B3_RECOMP_ID), the module, its load address, hashes of its inputs and the options.
// `b3recomp build` refuses generated code stamped by another recompiler and writes a stamp for
// the game library (see build.cpp).
inline constexpr const char* kGenStamp = "gen.stamp";
std::string file_hash(const std::filesystem::path& p);  // 16 hex digits, "missing" if unreadable
std::string text_hash(const std::string& s);
std::string read_text(const std::filesystem::path& p);  // "" if missing
void write_text(const std::filesystem::path& p, const std::string& s);

}  // namespace b3
