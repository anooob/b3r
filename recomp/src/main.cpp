// b3recomp: static recompiler driver.
//
//   b3recomp coverage <image.bin> <functions.tsv> [--base ADDR] [--report FILE]
//   b3recomp gen      <image.bin> <functions.tsv> <out_dir> [--base ADDR] [--chunk KIB]
//   b3recomp build    <gen_dir> <out_lib> --runtime-lib <b3port.lib> [--toolchain DIR] [--include DIR]
//                     [--obj-dir DIR] [--opt N] [--jobs N] [--define NAME[=VALUE]]   (see build.cpp)
//
// <functions.tsv> needs a header with at least `start` and `end` columns (hex,
// relative to the image start); a `name` column is optional.
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <atomic>
#include <thread>
#include <vector>

#include "b3_build_id.h"
#include "build.hpp"
#include "emit.hpp"

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#endif
#include "jumptable.hpp"

namespace fs = std::filesystem;
using namespace b3;

struct Fn {
    uint64_t start, end;
    std::string name;
};

struct Input {
    std::vector<uint8_t> image;
    uint64_t base = 0;
    std::vector<Fn> fns;
    std::unordered_set<uint64_t> starts;

    bool in_image(uint64_t pc) const { return pc >= base && pc + 4 <= base + image.size(); }
    uint32_t word(uint64_t pc) const {
        const uint8_t* p = &image[pc - base];
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }
};

static std::vector<std::string> split(const std::string& s, char d) {
    std::vector<std::string> out;
    std::string cur;
    for (char ch : s) {
        if (ch == d) { out.push_back(cur); cur.clear(); }
        else if (ch != '\r') cur += ch;
    }
    out.push_back(cur);
    return out;
}

// Makes every instruction an entry point (for small hand-written modules such as rtld,
// which computes entry addresses at run time): adds a function from each pc to the end
// of its original function.
static void add_all_entries(Input& in) {
    std::vector<Fn> extra;
    for (const Fn& f : in.fns)
        for (uint64_t pc = f.start + 4; pc < f.end; pc += 4)
            if (!in.starts.count(pc)) extra.push_back(Fn{pc, f.end, ""});
    for (const Fn& f : extra) {
        in.fns.push_back(f);
        in.starts.insert(f.start);
    }
    std::sort(in.fns.begin(), in.fns.end(), [](const Fn& a, const Fn& b) { return a.start < b.start; });
}

static Input load(const std::string& image_path, const std::string& tsv_path, uint64_t base) {
    Input in;
    in.base = base;
    std::ifstream f(image_path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open " + image_path);
    in.image.assign(std::istreambuf_iterator<char>(f), {});

    std::ifstream t(tsv_path);
    if (!t) throw std::runtime_error("cannot open " + tsv_path);
    std::string line;
    std::getline(t, line);
    auto hdr = split(line, '\t');
    auto col = [&](const char* n) {
        auto it = std::find(hdr.begin(), hdr.end(), n);
        return it == hdr.end() ? -1 : (int)(it - hdr.begin());
    };
    int cs = col("start"), ce = col("end"), cn = col("name");
    if (cs < 0 || ce < 0) throw std::runtime_error("functions.tsv needs start and end columns");
    while (std::getline(t, line)) {
        if (line.empty()) continue;
        auto v = split(line, '\t');
        Fn fn;
        fn.start = base + std::stoull(v[cs], nullptr, 16);
        fn.end = base + std::stoull(v[ce], nullptr, 16);
        if (cn >= 0 && cn < (int)v.size()) fn.name = v[cn];
        in.fns.push_back(fn);
        in.starts.insert(fn.start);
    }
    std::sort(in.fns.begin(), in.fns.end(), [](const Fn& a, const Fn& b) { return a.start < b.start; });
    return in;
}

struct Stats {
    uint64_t insns = 0, unsupported = 0, fns_complete = 0, fns_with_ij = 0, jt_resolved = 0, jt_failed = 0, tail_calls = 0, ij_local = 0, fns_all_targets = 0;
    std::unordered_map<uint32_t, std::pair<uint64_t, uint32_t>> unknown;  // key -> (count, example)
    std::vector<std::pair<uint64_t, const char*>> jt_failed_pcs;
};

static bool g_check_calls = false;

static JumpTableInput jt_input(const Input& in) {
    JumpTableInput j;
    j.word = [&in](uint64_t pc) { return in.in_image(pc) ? in.word(pc) : 0u; };
    j.read = [&in](uint64_t a, int n, uint64_t& v) {
        if (a < in.base || a + n > in.base + in.image.size()) return false;
        v = 0;
        for (int i = 0; i < n; i++) v |= (uint64_t)in.image[a - in.base + i] << (8 * i);
        return true;
    };
    return j;
}

static std::string gen_function(const Input& in, const Fn& f, Stats& st) {
    std::set<uint64_t> labels;
    std::map<uint64_t, std::vector<uint64_t>> tables;
    bool has_ij = false, all_targets = false;
    JumpTableInput jti = jt_input(in);
    for (uint64_t pc = f.start; pc < f.end && in.in_image(pc); pc += 4) {
        Flow fl = flow_of(in.word(pc), pc);
        if ((fl.kind == Flow::Jump || fl.kind == Flow::CondJump) && fl.target >= f.start && fl.target < f.end)
            labels.insert(fl.target);
        if (fl.kind == Flow::IndirectJump) {
            std::vector<uint64_t> t;
            bool is_br = (in.word(pc) & 0xFFFFFC1F) == 0xD61F0000;
            const char* why = is_br ? "" : "ret xN";
            if (is_br && resolve_jump_table(jti, f.start, f.end, pc, t, &why)) {
                st.jt_resolved++;
                labels.insert(t.begin(), t.end());
                tables[pc] = std::move(t);
            } else if (is_br && is_indirect_tail_call(jti, f.start, pc)) {
                st.tail_calls++;  // emitted as rt_dispatch + return
            } else {
                has_ij = true;
                if (is_computed_jump(jti, f.start, f.end, pc)) {
                    st.jt_failed++;
                    st.jt_failed_pcs.push_back({pc, why});
                    all_targets = true;
                } else {
                    st.ij_local++;
                }
            }
        }
    }
    // Unresolved indirect jumps go through a switch. Its cases are every instruction only if some
    // target may be computed; otherwise just the addresses the function itself takes.
    std::vector<uint64_t> ij_cases;
    if (all_targets) {
        for (uint64_t pc = f.start; pc < f.end; pc += 4) ij_cases.push_back(pc);
    } else if (has_ij) {
        std::set<uint64_t> a;
        code_addresses(jti, f.start, f.end, a);
        ij_cases.assign(a.begin(), a.end());
    }
    labels.insert(ij_cases.begin(), ij_cases.end());
    Emitter e;
    e.fstart = f.start;
    e.fend = f.end;
    e.is_function = [&](uint64_t a) { return in.starts.count(a) != 0; };
    e.word = jti.word;
    e.ij_switch = has_ij;
    e.check_calls = g_check_calls;
    e.jump_tables = &tables;
    if (!f.name.empty()) e.out += std::format("/* {} */\n", f.name);
    e.out += std::format("void {}(CPU* c) {{\n", fn_name(f.start));
    if (has_ij) e.out += "    uint64_t ij;\n";
    e.out += std::format("    c->dbg_fn = 0x{:X}ull;\n", f.start);

    bool complete = true;
    for (uint64_t pc = f.start; pc < f.end && in.in_image(pc); pc += 4) {
        if (labels.count(pc)) e.out += std::format("{}: ;\n", label_name(pc));
        uint32_t w = in.word(pc);
        st.insns++;
        if (!e.emit(w, pc)) {
            complete = false;
            st.unsupported++;
            auto& u = st.unknown[w & 0xFFE0FC00u];
            if (!u.first) u.second = w;
            u.first++;
        }
    }
    e.out += std::format("    rt_dispatch(c, 0x{:X}ull); return;\n", f.end);
    if (has_ij) {
        st.fns_with_ij++;
        if (all_targets) st.fns_all_targets++;
        e.out += "b3_ij:\n    switch (ij) {\n";
        for (uint64_t pc : ij_cases)
            e.out += std::format("    case 0x{:X}ull: goto {};\n", pc, label_name(pc));
        e.out += "    default: rt_dispatch(c, ij); return;\n    }\n";
    }
    e.out += "}\n\n";
    if (complete) st.fns_complete++;
    return e.out;
}

// Generates every function on all cores; returns the C per function, in order.
static std::vector<std::string> gen_all(const Input& in, Stats& st) {
    unsigned n = std::max(1u, std::thread::hardware_concurrency());
    std::vector<std::string> out(in.fns.size());
    std::vector<Stats> per(n);
    std::atomic<size_t> next{0};
    std::vector<std::thread> threads;
    for (unsigned t = 0; t < n; t++)
        threads.emplace_back([&, t] {
            for (size_t i; (i = next.fetch_add(64)) < in.fns.size();)
                for (size_t j = i; j < std::min(in.fns.size(), i + 64); j++) out[j] = gen_function(in, in.fns[j], per[t]);
        });
    for (auto& th : threads) th.join();
    for (const Stats& p : per) {
        st.insns += p.insns;
        st.unsupported += p.unsupported;
        st.fns_complete += p.fns_complete;
        st.fns_with_ij += p.fns_with_ij;
        st.jt_resolved += p.jt_resolved;
        st.jt_failed += p.jt_failed;
        st.tail_calls += p.tail_calls;
        st.ij_local += p.ij_local;
        st.fns_all_targets += p.fns_all_targets;
        for (const auto& [k, v] : p.unknown) {
            auto& u = st.unknown[k];
            if (!u.first) u.second = v.second;
            u.first += v.first;
        }
        st.jt_failed_pcs.insert(st.jt_failed_pcs.end(), p.jt_failed_pcs.begin(), p.jt_failed_pcs.end());
    }
    std::sort(st.jt_failed_pcs.begin(), st.jt_failed_pcs.end());
    return out;
}

static uint64_t parse_num(const std::string& s) { return std::stoull(s, nullptr, 0); }
static fs::path upath(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

static int cmd_coverage(const Input& in, const std::string& report) {
    Stats st;
    auto t0 = std::chrono::steady_clock::now();
    gen_all(in, st);
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("functions:      %zu (%llu fully supported, %.2f%%)\n", in.fns.size(),
                (unsigned long long)st.fns_complete, 100.0 * st.fns_complete / std::max<size_t>(1, in.fns.size()));
    std::printf("instructions:   %llu (%llu unsupported, %.3f%% supported)\n", (unsigned long long)st.insns,
                (unsigned long long)st.unsupported, 100.0 - 100.0 * st.unsupported / std::max<uint64_t>(1, st.insns));
    std::printf("indirect jumps: %llu jump tables resolved, %llu indirect tail calls, %llu to loaded targets, "
                "%llu possibly computed\n"
                "                functions with a dispatch switch: %llu (over every instruction: %llu)\n",
                (unsigned long long)st.jt_resolved, (unsigned long long)st.tail_calls, (unsigned long long)st.ij_local,
                (unsigned long long)st.jt_failed, (unsigned long long)st.fns_with_ij,
                (unsigned long long)st.fns_all_targets);
    std::printf("time:           %.2fs\n", secs);

    std::vector<std::pair<uint32_t, std::pair<uint64_t, uint32_t>>> v(st.unknown.begin(), st.unknown.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second.first > b.second.first; });
    if (!report.empty()) {
        std::ofstream o(report);
        o << "count\tkey\texample\n";
        for (auto& [k, cv] : v) o << std::format("{}\t0x{:08X}\t0x{:08X}\n", cv.first, k, cv.second);
        std::printf("unsupported encodings: %zu groups, written to %s\n", v.size(), report.c_str());
        std::ofstream j(report + ".jumps");
        for (auto [pc, why] : st.jt_failed_pcs) {  // unresolved BR with the 12 preceding instructions
            j << std::format("0x{:X} [{}]", pc, why);
            for (int k = 12; k >= 0; k--) j << std::format(" {:08X}", in.in_image(pc - 4 * k) ? in.word(pc - 4 * k) : 0);
            j << "\n";
        }
    }
    return 0;
}

// Writes only when the content changed, so incremental builds recompile only what moved.
static void write_if_changed(const fs::path& p, const std::string& content) {
    std::ifstream f(p, std::ios::binary);
    if (f) {
        std::string old((std::istreambuf_iterator<char>(f)), {});
        if (old == content) return;
    }
    f.close();
    std::ofstream o(p, std::ios::binary);
    o << content;
}

// Header for one generated file: declarations of just the functions its code names, instead of
// the module-wide functions.h, so that adding or removing a function elsewhere leaves the file
// (and its object) untouched.
static std::string file_prelude(const std::string& code) {
    std::set<std::string> names;
    auto ident = [](char ch) { return std::isalnum((unsigned char)ch) || ch == '_'; };
    for (size_t i = code.find("f_"); i != std::string::npos; i = code.find("f_", i + 2)) {
        if (i > 0 && ident(code[i - 1])) continue;
        size_t j = i + 2;
        while (j < code.size() && std::isxdigit((unsigned char)code[j])) j++;
        if (j == i + 2 || j >= code.size() || code[j] != '(') continue;
        names.insert(code.substr(i, j - i));
    }
    std::string h = "#include \"b3cpu.h\"\n";
    for (const auto& n : names) h += "void " + n + "(CPU* c);\n";
    return h + "\n";
}

static int cmd_gen(const Input& in, const std::string& out_dir, size_t chunk_kb, const std::string& module) {
    fs::create_directories(out_dir);
    std::string sfx = module.empty() ? "" : "_" + module;
    {
        std::string h = "#pragma once\n#include \"b3cpu.h\"\n#ifdef __cplusplus\nextern \"C\" {\n#endif\n";
        for (const Fn& f : in.fns) h += std::format("void {}(CPU* c);\n", fn_name(f.start));
        h += std::format("extern const uint64_t b3_fn_addrs{0}[];\nextern b3_fn const b3_fn_ptrs{0}[];\nextern const uint64_t b3_fn_count{0};\n", sfx);
        h += "#ifdef __cplusplus\n}\n#endif\n";
        write_if_changed(fs::path(out_dir) / "functions.h", h);
    }
    {
        std::string d = std::format("#include \"functions.h\"\nconst uint64_t b3_fn_addrs{}[] = {{\n", sfx);
        for (const Fn& f : in.fns) d += std::format("    0x{:X}ull,\n", f.start);
        d += std::format("}};\nb3_fn const b3_fn_ptrs{}[] = {{\n", sfx);
        for (const Fn& f : in.fns) d += std::format("    {},\n", fn_name(f.start));
        d += std::format("}};\nconst uint64_t b3_fn_count{} = {};\n", sfx, in.fns.size());
        write_if_changed(fs::path(out_dir) / "dispatch.c", d);
    }
    // Content-defined chunks: a new file starts before a function once the current file holds at
    // least `chunk_kb` KiB of C and the function's address hashes to a boundary marker (or the file
    // would grow past twice that). Boundaries depend only on nearby functions, so adding or
    // removing one changes one or two files instead of renumbering every later one. Files are
    // named after their first function.
    auto marker = [&](uint64_t a) {
        uint64_t z = (a - in.base) + 0x9E3779B97F4A7C15ull;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return ((z ^ (z >> 31)) & 15) == 0;
    };
    const size_t min_bytes = chunk_kb * 1024, max_bytes = 2 * min_bytes;
    Stats st;
    std::set<std::string> written;
    std::string o;
    uint64_t first = 0;
    auto flush = [&]() {
        if (o.empty()) return;
        std::string name = std::format("fns_{:08X}.c", first - in.base);
        write_if_changed(fs::path(out_dir) / name, file_prelude(o) + o);
        written.insert(name);
        o.clear();
    };
    std::vector<std::string> code = gen_all(in, st);
    for (size_t i = 0; i < in.fns.size(); i++) {
        const Fn& f = in.fns[i];
        if (!o.empty() && ((o.size() >= min_bytes && marker(f.start)) || o.size() + code[i].size() > max_bytes)) flush();
        if (o.empty()) first = f.start;
        o += code[i];
        std::string().swap(code[i]);
    }
    flush();
    for (const auto& de : fs::directory_iterator(out_dir)) {  // files from an earlier chunking
        std::string n = de.path().filename().string();
        if (n.starts_with("fns_") && n.ends_with(".c") && !written.count(n)) fs::remove(de.path());
    }
    size_t files = written.size();
    std::printf("generated %zu functions in %zu files (%llu instructions, %llu unsupported; jump tables %llu resolved, %llu possibly computed jumps, %llu functions with a full switch)\n",
                in.fns.size(), files, (unsigned long long)st.insns, (unsigned long long)st.unsupported,
                (unsigned long long)st.jt_resolved, (unsigned long long)st.jt_failed, (unsigned long long)st.fns_all_targets);
    return 0;
}

// Command-line arguments as UTF-8. On Windows argv uses the ANSI code page, which cannot hold
// every path, so the arguments are read from the wide command line instead.
static std::vector<std::string> utf8_args(int argc, char** argv) {
#ifdef _WIN32
    std::vector<std::string> r;
    int n = 0;
    if (LPWSTR* w = CommandLineToArgvW(GetCommandLineW(), &n)) {
        for (int i = 0; i < n; i++) {
            int len = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, nullptr, 0, nullptr, nullptr);
            std::string s(len > 0 ? len - 1 : 0, '\0');
            if (len > 1) WideCharToMultiByte(CP_UTF8, 0, w[i], -1, s.data(), len, nullptr, nullptr);
            r.push_back(std::move(s));
        }
        LocalFree(w);
        return r;
    }
#endif
    return std::vector<std::string>(argv, argv + argc);
}

int main(int argc, char** argv) {
    try {
        const std::vector<std::string> args = utf8_args(argc, argv);
        std::vector<std::string> a(args.begin() + 1, args.end());
        uint64_t base = 0;
        size_t chunk = 768;  // KiB of C per generated file (minimum)
        std::string report, module;
        std::vector<std::string> pos;
        bool all_entries = false;
        BuildOptions bo;
        bo.self_dir = fs::absolute(upath(args[0])).parent_path();
        bo.include_dir = bo.self_dir / ".." / "include";  // recomp/build -> recomp/include; bundle: include/
        for (size_t i = 0; i < a.size(); i++) {
            if (a[i] == "--base" && i + 1 < a.size()) base = parse_num(a[++i]);
            else if (a[i] == "--check-calls") g_check_calls = true;
            else if (a[i] == "--all-entries") all_entries = true;
            else if (a[i] == "--module" && i + 1 < a.size()) module = a[++i];
            else if (a[i] == "--chunk" && i + 1 < a.size()) chunk = (size_t)parse_num(a[++i]);
            else if (a[i] == "--report" && i + 1 < a.size()) report = a[++i];
            else if (a[i] == "--runtime-lib" && i + 1 < a.size()) bo.runtime_lib = upath(a[++i]);
            else if (a[i] == "--toolchain" && i + 1 < a.size()) bo.toolchain = upath(a[++i]);
            else if (a[i] == "--include" && i + 1 < a.size()) bo.include_dir = upath(a[++i]);
            else if (a[i] == "--obj-dir" && i + 1 < a.size()) bo.obj_dir = upath(a[++i]);
            else if (a[i] == "--opt" && i + 1 < a.size()) bo.opt = std::clamp((int)parse_num(a[++i]), 0, 3);
            else if (a[i] == "--jobs" && i + 1 < a.size()) bo.jobs = (unsigned)parse_num(a[++i]);
            else if (a[i] == "--define" && i + 1 < a.size()) bo.defines.push_back(a[++i]);
            else pos.push_back(a[i]);
        }
        if (pos.size() >= 3 && pos[0] == "coverage") return cmd_coverage(load(pos[1], pos[2], base), report);
        if (pos.size() >= 4 && pos[0] == "gen") {
            // Skip the module when its stamp shows the same recompiler, inputs and options.
            const fs::path stamp_path = upath(pos[3]) / kGenStamp;
            const std::string stamp = std::format(
                "recomp {}\nmodule {}\nbase 0x{:X}\nimage {}\nfunctions {}\noptions chunk={} all_entries={} check_calls={}\n",
                B3_RECOMP_ID, module, base, file_hash(upath(pos[1])), file_hash(upath(pos[2])), chunk, (int)all_entries,
                (int)g_check_calls);
            if (read_text(stamp_path) == stamp) {
                std::printf("up to date (%s)\n", pos[3].c_str());
                return 0;
            }
            std::error_code ec;
            fs::remove(stamp_path, ec);  // no stamp while the files are being rewritten
            Input in = load(pos[1], pos[2], base);
            if (all_entries) add_all_entries(in);
            int rc = cmd_gen(in, pos[3], chunk, module);
            if (rc == 0) write_text(stamp_path, stamp);
            return rc;
        }
        if (pos.size() >= 1 && pos[0] == "--version") {
            std::printf("b3recomp %s\n", B3_RECOMP_ID);
            return 0;
        }
        if (pos.size() >= 3 && pos[0] == "build") {
            bo.gen_dir = upath(pos[1]);
            bo.out_lib = upath(pos[2]);
            return cmd_build(bo);
        }
        std::fprintf(stderr,
                     "usage:\n  b3recomp coverage <image.bin> <functions.tsv> [--base A] [--report FILE]\n"
                     "  b3recomp gen <image.bin> <functions.tsv> <out_dir> [--base A] [--chunk KIB] [--module NAME] [--check-calls]\n"
                     "  b3recomp build <gen_dir> <out_lib> --runtime-lib <b3port.lib> [--toolchain DIR] [--include DIR]\n"
                     "                [--obj-dir DIR] [--opt N] [--jobs N] [--define NAME[=VALUE]]\n");
        return 2;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "error: %s\n", ex.what());
        return 1;
    }
}
