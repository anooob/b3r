// b3recomp: static recompiler driver.
//
//   b3recomp coverage <image.bin> <functions.tsv> [--base ADDR] [--report FILE]
//   b3recomp gen      <image.bin> <functions.tsv> <out_dir> [--base ADDR] [--chunk N]
//
// <functions.tsv> needs a header with at least `start` and `end` columns (hex,
// relative to the image start); a `name` column is optional.
#include <algorithm>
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
#include <vector>

#include "emit.hpp"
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
    uint64_t insns = 0, unsupported = 0, fns_complete = 0, fns_with_ij = 0, jt_resolved = 0, jt_failed = 0, tail_calls = 0;
    std::unordered_map<uint32_t, std::pair<uint64_t, uint32_t>> unknown;  // key -> (count, example)
    std::vector<uint64_t> jt_failed_pcs;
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
    bool has_ij = false;
    JumpTableInput jti = jt_input(in);
    for (uint64_t pc = f.start; pc < f.end && in.in_image(pc); pc += 4) {
        Flow fl = flow_of(in.word(pc), pc);
        if ((fl.kind == Flow::Jump || fl.kind == Flow::CondJump) && fl.target >= f.start && fl.target < f.end)
            labels.insert(fl.target);
        if (fl.kind == Flow::IndirectJump) {
            std::vector<uint64_t> t;
            bool is_br = (in.word(pc) & 0xFFFFFC1F) == 0xD61F0000;
            if (is_br && resolve_jump_table(jti, f.start, f.end, pc, t)) {
                st.jt_resolved++;
                labels.insert(t.begin(), t.end());
                tables[pc] = std::move(t);
            } else if (is_br && is_indirect_tail_call(jti, f.start, pc)) {
                st.tail_calls++;  // emitted as rt_dispatch + return
            } else {
                st.jt_failed++;
                st.jt_failed_pcs.push_back(pc);
                has_ij = true;
            }
        }
    }
    Emitter e;
    e.fstart = f.start;
    e.fend = f.end;
    e.is_function = [&](uint64_t a) { return in.starts.count(a) != 0; };
    e.word = jti.word;
    e.all_labels = has_ij;
    e.check_calls = g_check_calls;
    e.jump_tables = &tables;
    if (!f.name.empty()) e.out += std::format("/* {} */\n", f.name);
    e.out += std::format("void {}(CPU* c) {{\n", fn_name(f.start));
    if (has_ij) e.out += "    uint64_t ij;\n";
    e.out += std::format("    c->dbg_fn = 0x{:X}ull;\n", f.start);

    bool complete = true;
    for (uint64_t pc = f.start; pc < f.end && in.in_image(pc); pc += 4) {
        if (has_ij || labels.count(pc)) e.out += std::format("{}: ;\n", label_name(pc));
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
        e.out += "b3_ij:\n    switch (ij) {\n";
        for (uint64_t pc = f.start; pc < f.end; pc += 4)
            e.out += std::format("    case 0x{:X}ull: goto {};\n", pc, label_name(pc));
        e.out += "    default: rt_dispatch(c, ij); return;\n    }\n";
    }
    e.out += "}\n\n";
    if (complete) st.fns_complete++;
    return e.out;
}

static uint64_t parse_num(const std::string& s) { return std::stoull(s, nullptr, 0); }

static int cmd_coverage(const Input& in, const std::string& report) {
    Stats st;
    auto t0 = std::chrono::steady_clock::now();
    for (const Fn& f : in.fns) gen_function(in, f, st);
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("functions:      %zu (%llu fully supported, %.2f%%)\n", in.fns.size(),
                (unsigned long long)st.fns_complete, 100.0 * st.fns_complete / std::max<size_t>(1, in.fns.size()));
    std::printf("instructions:   %llu (%llu unsupported, %.3f%% supported)\n", (unsigned long long)st.insns,
                (unsigned long long)st.unsupported, 100.0 - 100.0 * st.unsupported / std::max<uint64_t>(1, st.insns));
    std::printf("indirect jumps: %llu jump tables resolved, %llu indirect tail calls, %llu unresolved "
                "(functions using catch-all dispatch: %llu)\n",
                (unsigned long long)st.jt_resolved, (unsigned long long)st.tail_calls, (unsigned long long)st.jt_failed,
                (unsigned long long)st.fns_with_ij);
    std::printf("time:           %.2fs\n", secs);

    std::vector<std::pair<uint32_t, std::pair<uint64_t, uint32_t>>> v(st.unknown.begin(), st.unknown.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second.first > b.second.first; });
    if (!report.empty()) {
        std::ofstream o(report);
        o << "count\tkey\texample\n";
        for (auto& [k, cv] : v) o << std::format("{}\t0x{:08X}\t0x{:08X}\n", cv.first, k, cv.second);
        std::printf("unsupported encodings: %zu groups, written to %s\n", v.size(), report.c_str());
        std::ofstream j(report + ".jumps");
        for (uint64_t pc : st.jt_failed_pcs) {  // unresolved BR with the 12 preceding instructions
            j << std::format("0x{:X}", pc);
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

static int cmd_gen(const Input& in, const std::string& out_dir, size_t chunk, const std::string& module) {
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
    Stats st;
    size_t files = 0;
    for (size_t i = 0; i < in.fns.size(); i += chunk) {
        std::string o = "#include \"functions.h\"\n\n";
        for (size_t j = i; j < std::min(in.fns.size(), i + chunk); j++) o += gen_function(in, in.fns[j], st);
        write_if_changed(fs::path(out_dir) / std::format("fns_{:04}.c", files++), o);
    }
    std::printf("generated %zu functions in %zu files (%llu instructions, %llu unsupported; jump tables %llu resolved, %llu catch-all)\n",
                in.fns.size(), files, (unsigned long long)st.insns, (unsigned long long)st.unsupported,
                (unsigned long long)st.jt_resolved, (unsigned long long)st.jt_failed);
    return 0;
}

int main(int argc, char** argv) {
    try {
        std::vector<std::string> a(argv + 1, argv + argc);
        uint64_t base = 0;
        size_t chunk = 500;
        std::string report, module;
        std::vector<std::string> pos;
        bool all_entries = false;
        for (size_t i = 0; i < a.size(); i++) {
            if (a[i] == "--base" && i + 1 < a.size()) base = parse_num(a[++i]);
            else if (a[i] == "--check-calls") g_check_calls = true;
            else if (a[i] == "--all-entries") all_entries = true;
            else if (a[i] == "--module" && i + 1 < a.size()) module = a[++i];
            else if (a[i] == "--chunk" && i + 1 < a.size()) chunk = (size_t)parse_num(a[++i]);
            else if (a[i] == "--report" && i + 1 < a.size()) report = a[++i];
            else pos.push_back(a[i]);
        }
        if (pos.size() >= 3 && pos[0] == "coverage") return cmd_coverage(load(pos[1], pos[2], base), report);
        if (pos.size() >= 4 && pos[0] == "gen") {
            Input in = load(pos[1], pos[2], base);
            if (all_entries) add_all_entries(in);
            return cmd_gen(in, pos[3], chunk, module);
        }
        std::fprintf(stderr,
                     "usage:\n  b3recomp coverage <image.bin> <functions.tsv> [--base A] [--report FILE]\n"
                     "  b3recomp gen <image.bin> <functions.tsv> <out_dir> [--base A] [--chunk N] [--module NAME] [--check-calls]\n");
        return 2;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "error: %s\n", ex.what());
        return 1;
    }
}
