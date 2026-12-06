// Turning the decrypted ExeFS into the recompiler's inputs (formerly tools/b3tool, Python):
//   <mod>.image.bin   flat, unrelocated memory image (text | rodata | data | zeroed bss)
//   <mod>.json        segments, build ID, MOD0 / dynamic section, relocation counts
//   <mod>.symbols.tsv dynamic symbols
//   main.npdm.json    process settings, services, system calls
//   <mod>.functions.tsv  every function (from unwind tables, symbols, PLT stubs, calls, pointers)
// The files are byte-identical to what the Python tools wrote.
#pragma once
#include <map>
#include <string>
#include <vector>

#include "util.hpp"

namespace b3s {

Bytes lz4_decompress_block(const uint8_t* src, size_t n, size_t out_size);

// One NSO: writes its three files into `out_dir` and returns its info (the <mod>.json content).
Json dump_nso(const std::string& name, const Bytes& data, const fs::path& out_dir);
Json parse_npdm(const Bytes& data);

// Analyses every ExeFS file (name -> content) into `analysis_dir`; returns the "exefs" part of
// extract_report.json (per file: size, sha256, kind, build_id, ...).
Json analyse_exefs(const std::map<std::string, Bytes>& files, const fs::path& analysis_dir);

// Function discovery for every module in `analysis_dir` (or only `modules`): writes
// <mod>.functions.tsv.
void analyse_code(const fs::path& analysis_dir, std::vector<std::string> modules = {});

// The port layout from the analysis: guest addresses of the modules (layout.txt) and the game
// library's module table (gen/modules.c).
struct PortModule {
    std::string name;
    uint64_t base;
    fs::path image, functions;
};
// Where the game reads its RomFS from: a decrypted image (romfs.bin), or straight from the game
// file, decrypting as it reads: the Program NCA at nca_offset/nca_size in it, keys from prod.keys.
struct RomfsSource {
    fs::path image;
    fs::path game, keys;
    uint64_t nca_offset = 0, nca_size = 0;
};
std::vector<PortModule> write_layout(const fs::path& analysis_dir, const fs::path& port_dir, const RomfsSource& romfs,
                                     const fs::path& userdata, uint64_t base = 0x80000000);

}  // namespace b3s
