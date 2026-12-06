// Function discovery (port of tools/b3tool/code.py, ehframe.py, a64.py, module.py): finds every
// function of a module and writes <mod>.functions.tsv, which the recompiler reads. The Python
// version also writes developer reports (code.json, Ghidra symbols, PHASE2_SUMMARY.md); those are
// not needed to build the game and are left to it.
#include <algorithm>
#include <cstdio>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include "analysis.hpp"

namespace b3s {
namespace {

constexpr uint32_t R_AARCH64_ABS64 = 257, R_AARCH64_GLOB_DAT = 1025, R_AARCH64_JUMP_SLOT = 1026,
                   R_AARCH64_RELATIVE = 1027;
constexpr unsigned STT_FUNC = 2;

int64_t sext(uint64_t v, int bits) { return (v & (1ull << (bits - 1))) ? (int64_t)v - (int64_t)(1ull << bits) : (int64_t)v; }

// ---------------------------------------------------------------- module (image + json)
struct Sym {
    std::string name;
    uint64_t value, size;
    unsigned type, bind;
    uint16_t shndx;
    bool defined() const { return shndx != 0; }
};
struct Reloc {
    uint64_t offset;
    uint32_t type, sym;
    int64_t addend;
};

struct Module {
    std::string name;
    Json info;
    Bytes image;
    uint64_t t0 = 0, t1 = 0;
    std::map<std::string, uint64_t> dyn;  // first value of each dynamic tag
    std::vector<Sym> symbols;
    std::vector<Reloc> relocs;

    Module(const fs::path& dir, const std::string& n) : name(n) {
        info = Json::parse(read_text(dir / (n + ".json")));
        image = read_file(dir / (n + ".image.bin"));
        for (const Json& s : info.at("segments").arr)
            if (s.at("name").s == "text") {
                t0 = (uint64_t)s.at("mem_offset").i;
                t1 = t0 + (uint64_t)s.at("size").i;
            }
        uint64_t ro = 0;
        for (const Json& s : info.at("segments").arr)
            if (s.at("name").s == "rodata") ro = (uint64_t)s.at("mem_offset").i;
        if (const Json* d = info.find("dynamic"); d && d->kind == Json::Obj)
            for (auto& [k, v] : d->obj)
                if (!v.arr.empty()) dyn[k] = std::stoull(v.arr[0].s, nullptr, 16);
        const Json& rr = info.at("rodata_relative");
        uint64_t sym_off = ro + rr.at("dynsym").at("offset").i, count = rr.at("dynsym").at("size").i / 24;
        uint64_t str_off = ro + rr.at("dynstr").at("offset").i, str_size = rr.at("dynstr").at("size").i;
        for (uint64_t i = 0; i < count; i++) {
            size_t e = (size_t)(sym_off + 24 * i);
            uint32_t no = rd32(image, e);
            std::string nm;
            for (uint64_t k = no; k < str_size && image[str_off + k]; k++) nm += (char)image[str_off + k];
            symbols.push_back({nm, rd64(image, e + 8), rd64(image, e + 16), (unsigned)(image[e + 4] & 0xF),
                               (unsigned)(image[e + 4] >> 4), rd16(image, e + 6)});
        }
        read_relocs("RELA", "RELASZ");
        read_relocs("JMPREL", "PLTRELSZ");
    }
    uint64_t dynv(const char* k) const {
        auto it = dyn.find(k);
        return it == dyn.end() ? 0 : it->second;
    }
    void read_relocs(const char* off_key, const char* size_key) {
        uint64_t off = dynv(off_key), size = dynv(size_key);
        if (!off || !size) return;
        for (uint64_t i = 0; i < size / 24; i++) {
            size_t p = (size_t)(off + 24 * i);
            uint64_t info_ = rd64(image, p + 8);
            relocs.push_back({rd64(image, p), (uint32_t)info_, (uint32_t)(info_ >> 32), (int64_t)rd64(image, p + 16)});
        }
    }
    bool in_text(uint64_t a) const { return t0 <= a && a < t1; }
};

// ---------------------------------------------------------------- .eh_frame_hdr
struct Eh {
    const Bytes& b;
    uint64_t uleb(size_t& pos) {
        uint64_t r = 0;
        int sh = 0;
        for (;;) {
            uint8_t x = rd8(b, pos++);
            if (sh < 64) r |= (uint64_t)(x & 0x7F) << sh;
            sh += 7;
            if (!(x & 0x80)) return r;
        }
    }
    int64_t sleb(size_t& pos) {
        int64_t r = 0;
        int sh = 0;
        for (;;) {
            uint8_t x = rd8(b, pos++);
            if (sh < 64) r |= (int64_t)(x & 0x7F) << sh;
            sh += 7;
            if (!(x & 0x80)) {
                if ((x & 0x40) && sh < 64) r -= (int64_t)1 << sh;
                return r;
            }
        }
    }
    uint64_t encoded(size_t& pos, uint8_t enc, uint64_t datarel = 0, bool apply = true) {
        const size_t start = pos;
        const uint8_t fmt = enc & 0x0F, app = enc & 0x70;
        uint64_t v;
        switch (fmt) {
        case 0x01: v = uleb(pos); break;
        case 0x09: v = (uint64_t)sleb(pos); break;
        case 0x00: case 0x04: v = rd64(b, pos); pos += 8; break;
        case 0x02: v = rd16(b, pos); pos += 2; break;
        case 0x03: v = rd32(b, pos); pos += 4; break;
        case 0x0A: v = (uint64_t)(int64_t)(int16_t)rd16(b, pos); pos += 2; break;
        case 0x0B: v = (uint64_t)(int64_t)(int32_t)rd32(b, pos); pos += 4; break;
        case 0x0C: v = rd64(b, pos); pos += 8; break;
        default: throw Error(std::format("unsupported pointer encoding 0x{:02X}", enc));
        }
        if (apply) {
            if (app == 0x10) v += start;
            else if (app == 0x30) v += datarel;
            else if (app != 0) throw Error(std::format("unsupported pointer application 0x{:02X}", app));
        }
        return v;
    }
    uint8_t cie_encoding(size_t addr) {
        uint32_t length = rd32(b, addr);
        size_t pos = addr + 4;
        if (length == 0xFFFFFFFF) pos += 8;
        pos += 4;
        uint8_t version = rd8(b, pos++);
        std::string aug;
        while (rd8(b, pos)) aug += (char)b[pos++];
        pos++;
        if (aug.find("eh") != std::string::npos) pos += 8;
        uleb(pos);
        sleb(pos);
        if (version == 1) pos += 1;
        else uleb(pos);
        uint8_t enc = 0;
        if (!aug.empty() && aug[0] == 'z') {
            uleb(pos);
            for (size_t k = 1; k < aug.size(); k++) {
                char ch = aug[k];
                if (ch == 'R') enc = rd8(b, pos++);
                else if (ch == 'L') pos++;
                else if (ch == 'P') {
                    uint8_t penc = rd8(b, pos++);
                    encoded(pos, penc & 0x7F);
                } else if (ch == 'S' || ch == 'B') continue;
                else break;
            }
        }
        return enc;
    }
    std::vector<std::pair<uint64_t, uint64_t>> functions(size_t hdr) {
        uint8_t version = rd8(b, hdr), ptr_enc = rd8(b, hdr + 1), cnt_enc = rd8(b, hdr + 2), tbl_enc = rd8(b, hdr + 3);
        if (version != 1) throw Error(std::format("unexpected .eh_frame_hdr version {}", version));
        size_t pos = hdr + 4;
        encoded(pos, ptr_enc, hdr);
        if (cnt_enc == 0xFF || tbl_enc == 0xFF) throw Error(".eh_frame_hdr has no search table");
        uint64_t count = encoded(pos, cnt_enc, hdr);
        std::unordered_map<size_t, uint8_t> cies;
        std::vector<std::pair<uint64_t, uint64_t>> out;
        for (uint64_t i = 0; i < count; i++) {
            uint64_t loc = encoded(pos, tbl_enc, hdr), fde = encoded(pos, tbl_enc, hdr);
            uint32_t length = rd32(b, (size_t)fde);
            size_t p = (size_t)fde + 4;
            if (length == 0xFFFFFFFF) p += 8;
            size_t cie_ptr = p;
            uint32_t cie_off = rd32(b, p);
            p += 4;
            size_t cie = cie_ptr - cie_off;
            auto it = cies.find(cie);
            uint8_t enc = it != cies.end() ? it->second : (cies[cie] = cie_encoding(cie));
            uint64_t begin = encoded(p, enc), rng = encoded(p, enc & 0x0F, 0, false);
            if (begin != loc) throw Error(std::format("FDE at 0x{:X} disagrees with search table (0x{:X} vs 0x{:X})", fde, begin, loc));
            out.push_back({begin, begin + rng});
        }
        std::sort(out.begin(), out.end());
        return out;
    }
};

// ---------------------------------------------------------------- instruction scan (a64.py)
struct Scan {
    std::vector<uint32_t> words;
    std::vector<std::pair<uint64_t, uint64_t>> calls, jumps, br, svc, refs;
    std::vector<uint64_t> blr;
};

Scan scan(const Bytes& image, uint64_t t0, uint64_t t1) {
    Scan r;
    size_t n = (size_t)((t1 - t0) / 4);
    r.words.resize(n);
    for (size_t i = 0; i < n; i++) r.words[i] = rd32(&image[t0 + 4 * i]);
    std::unordered_map<uint32_t, uint64_t> page;
    uint64_t pc = t0 - 4;
    for (uint32_t w : r.words) {
        pc += 4;
        uint32_t top = w >> 26;
        if (top == 0x25) { r.calls.push_back({pc, pc + (sext(w & 0x3FFFFFF, 26) << 2)}); continue; }
        if (top == 0x05) { r.jumps.push_back({pc, pc + (sext(w & 0x3FFFFFF, 26) << 2)}); continue; }
        uint32_t op0 = (w >> 25) & 0xF;
        if (op0 == 8 || op0 == 9) {
            if ((w & 0x9F000000) == 0x90000000) {  // ADRP
                int64_t imm = sext((((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3), 21) * 4096;
                page[w & 31] = (pc & ~0xFFFull) + imm;
            } else if ((w & 0xFF800000) == 0x91000000) {  // ADD Xd, Xn, #imm
                uint32_t rn = (w >> 5) & 31;
                auto it = page.find(rn);
                if (it != page.end()) {
                    uint64_t imm = (w >> 10) & 0xFFF;
                    if ((w >> 22) & 1) imm <<= 12;
                    uint64_t t = it->second + imm;
                    page.erase(it);
                    if (t0 <= t && t < t1) r.refs.push_back({pc, t});
                }
            } else if ((w & 0x9F000000) == 0x10000000) {  // ADR
                uint64_t t = pc + sext((((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3), 21);
                if (t0 <= t && t < t1) r.refs.push_back({pc, t});
            }
        } else if (op0 == 10 || op0 == 11) {
            if ((w & 0xFF000010) == 0x54000000 || (w & 0x7C000000) == 0x34000000) {
            } else if ((w & 0xFFFFFC1F) == 0xD61F0000) r.br.push_back({pc, (w >> 5) & 31});
            else if ((w & 0xFFFFFC1F) == 0xD63F0000) r.blr.push_back(pc);
            else if ((w & 0xFFFFFC1F) == 0xD65F0000) {
            } else if ((w & 0xFFE0001F) == 0xD4000001) r.svc.push_back({pc, (w >> 5) & 0xFFFF});
        }
    }
    return r;
}

std::vector<std::pair<uint64_t, uint64_t>> plt_stubs(const std::vector<uint32_t>& words, uint64_t base) {
    std::vector<std::pair<uint64_t, uint64_t>> out;
    for (size_t i = 3; i < words.size(); i++) {
        if (words[i] != 0xD61F0220) continue;
        uint32_t adrp = words[i - 3], ldr = words[i - 2], add = words[i - 1];
        if ((adrp & 0x9F00001F) != 0x90000010 || (ldr & 0xFFC003FF) != 0xF9400211 || (add & 0xFFC003FF) != 0x91000210) continue;
        uint64_t pc = base + 4 * (i - 3);
        uint64_t pg = (pc & ~0xFFFull) + sext((((adrp >> 5) & 0x7FFFF) << 2) | ((adrp >> 29) & 3), 21) * 4096;
        out.push_back({pc, pg + ((ldr >> 10) & 0xFFF) * 8});
    }
    return out;
}

// ---------------------------------------------------------------- names
// Readable a::b::c for common Itanium nested names; the raw name otherwise.
std::string short_demangle(const std::string& s) {
    if (s.rfind("_Z", 0) != 0) return s;
    size_t i = 2;
    std::vector<std::string> parts;
    bool nested = s.rfind("_ZN", 0) == 0;
    if (nested) {
        i = 3;
        while (i < s.size() && std::string("KVrRO").find(s[i]) != std::string::npos) i++;
    }
    auto digit = [](char c) { return c >= '0' && c <= '9'; };
    while (i < s.size()) {
        char c = s[i];
        if (digit(c)) {
            size_t j = i;
            while (j < s.size() && digit(s[j])) j++;
            size_t n = std::stoull(s.substr(i, j - i));
            parts.push_back(j < s.size() ? s.substr(j, n) : "");
            i = j + n;
            if (!nested) break;
        } else if (nested && s.compare(i, 2, "St") == 0) {
            parts.push_back("std");
            i += 2;
        } else if (nested && (c == 'C' || c == 'D') && i + 1 < s.size() && digit(s[i + 1]) && !parts.empty()) {
            std::string last = parts.back().substr(0, parts.back().find('<'));
            parts.push_back((c == 'D' ? "~" : "") + last);
            i += 2;
        } else if (nested && c == 'I' && !parts.empty()) {
            parts.back() += "<...>";
            int depth = 0;
            while (i < s.size()) {
                if (s[i] == 'I') depth++;
                else if (s[i] == 'E') {
                    depth--;
                    if (depth == 0) { i++; break; }
                }
                i++;
            }
        } else if (nested && c == 'E') {
            break;
        } else {
            return s;
        }
    }
    if (parts.empty()) return s;
    std::string r;
    for (size_t k = 0; k < parts.size(); k++) r += (k ? "::" : "") + parts[k];
    return r;
}

// ---------------------------------------------------------------- function map
enum Src : uint8_t { EH = 1, SYM = 2, PLT = 4, BL = 8, PTR = 16, ADDR = 32 };
const char* src_names[6] = {"eh", "sym", "plt", "bl", "ptr", "addr"};

struct FunctionMap {
    std::map<uint64_t, uint8_t> sources;
    std::unordered_map<uint64_t, uint64_t> ends;
    std::unordered_map<uint64_t, std::string> names;
    std::vector<uint64_t> starts, bounds;

    void add(uint64_t a, uint8_t src, std::optional<uint64_t> end = {}, const std::string& name = "") {
        sources[a] |= src;
        if (end && !ends.count(a)) ends[a] = *end;
        if (!name.empty() && !names.count(a)) names[a] = name;
    }
    bool has(uint64_t a) const { return sources.count(a) != 0; }
    void finalise(uint64_t text_end) {
        starts.clear();
        bounds.clear();
        for (auto& [a, _] : sources) starts.push_back(a);
        for (size_t i = 0; i < starts.size(); i++) {
            uint64_t nxt = i + 1 < starts.size() ? starts[i + 1] : text_end;
            auto it = ends.find(starts[i]);
            bounds.push_back(it != ends.end() && it->second ? it->second : nxt);
        }
    }
    long containing(uint64_t pc) const {
        auto it = std::upper_bound(starts.begin(), starts.end(), pc);
        long i = (long)(it - starts.begin()) - 1;
        return i >= 0 && pc < bounds[i] ? i : -1;
    }
};

long range_lookup(const std::vector<std::pair<uint64_t, uint64_t>>& r, const std::vector<uint64_t>& starts, uint64_t pc) {
    auto it = std::upper_bound(starts.begin(), starts.end(), pc);
    long i = (long)(it - starts.begin()) - 1;
    return i >= 0 && pc < r[i].second ? i : -1;
}

void analyse_module(const fs::path& dir, const std::string& name) {
    Module m(dir, name);
    const uint64_t t0 = m.t0, t1 = m.t1;
    FunctionMap fm;

    // 1. Unwind tables
    std::vector<std::pair<uint64_t, uint64_t>> eh;
    if (const Json* mod0 = m.info.find("mod0"); mod0 && mod0->kind == Json::Obj &&
                                               mod0->at("eh_frame_hdr_end").i > mod0->at("eh_frame_hdr_start").i)
        eh = Eh{m.image}.functions((size_t)mod0->at("eh_frame_hdr_start").i);
    for (auto& [a, b] : eh) fm.add(a, EH, b);
    std::vector<uint64_t> eh_starts;
    for (auto& [a, _] : eh) eh_starts.push_back(a);

    // 2. Defined function symbols
    for (const Sym& s : m.symbols)
        if (s.defined() && !s.name.empty() && m.in_text(s.value) && (s.type == STT_FUNC || s.type == 0))
            fm.add(s.value, SYM, s.size ? std::optional<uint64_t>(s.value + s.size) : std::nullopt, s.name);

    // 2b. Module entry `b start` (rtld)
    uint32_t w0 = rd32(m.image, (size_t)t0);
    if ((w0 & 0xFC000000) == 0x14000000) {
        uint64_t tgt = t0 + (sext(w0 & 0x3FFFFFF, 26) << 2);
        fm.add(t0, SYM, t0 + 4, "__module_entry");
        if (t0 < tgt && tgt < t1 && range_lookup(eh, eh_starts, tgt) < 0) fm.add(tgt, SYM, std::nullopt, "__module_start");
    }

    // 3. Instruction scan
    Scan sr = scan(m.image, t0, t1);
    const auto& words = sr.words;

    // 4. PLT stubs
    std::unordered_map<uint64_t, std::string> got_names;
    for (const Reloc& r : m.relocs)
        if (r.type == R_AARCH64_JUMP_SLOT) got_names[r.offset] = m.symbols.at(r.sym).name;
    std::unordered_map<uint64_t, std::string> plt;
    for (auto& [stub, slot] : plt_stubs(words, t0)) {
        auto it = got_names.find(slot);
        if (it != got_names.end()) {
            plt[stub] = it->second;
            fm.add(stub, PLT, stub + 16, it->second);
        }
    }
    for (size_t i = 0; i + 4 < words.size(); i++)
        if (words[i] == 0xA9BF7BF0 && (words[i + 1] & 0x9F00001F) == 0x90000010 && words[i + 4] == 0xD61F0220)
            fm.add(t0 + 4 * i, PLT, t0 + 4 * i + 0x20, "__plt0");

    // 5. Code pointers in data
    std::set<uint64_t> ptr_targets;
    for (const Reloc& r : m.relocs) {
        if (r.type == R_AARCH64_RELATIVE && m.in_text((uint64_t)r.addend)) ptr_targets.insert((uint64_t)r.addend);
        else if ((r.type == R_AARCH64_ABS64 || r.type == R_AARCH64_GLOB_DAT) && r.sym && m.symbols.at(r.sym).defined()) {
            uint64_t v = m.symbols.at(r.sym).value + (uint64_t)r.addend;
            if (m.in_text(v)) ptr_targets.insert(v);
        }
    }

    // 6. Call targets and data pointers outside unwind ranges start new functions
    std::set<uint64_t> bl_targets;
    for (auto& [_, t] : sr.calls) bl_targets.insert(t);
    for (uint64_t t : bl_targets) {
        if (!m.in_text(t)) continue;
        if (fm.has(t)) fm.sources[t] |= BL;
        else if (range_lookup(eh, eh_starts, t) < 0) fm.add(t, BL);
    }
    for (uint64_t t : ptr_targets) {
        if (fm.has(t)) fm.sources[t] |= PTR;
        else if (range_lookup(eh, eh_starts, t) < 0) fm.add(t, PTR);
    }
    // Code after a RET outside unwind ranges is a new function, unless it is padding or a direct
    // branch crosses that point.
    auto branch_target = [&](size_t i) -> std::optional<uint64_t> {
        uint32_t w = words[i];
        uint64_t pc = t0 + 4 * i;
        if ((w & 0xFC000000) == 0x14000000) return pc + (sext(w & 0x3FFFFFF, 26) << 2);
        if ((w & 0xFF000010) == 0x54000000 || (w & 0x7E000000) == 0x34000000) return pc + (sext((w >> 5) & 0x7FFFF, 19) << 2);
        if ((w & 0x7E000000) == 0x36000000) return pc + (sext((w >> 5) & 0x3FFF, 14) << 2);
        return std::nullopt;
    };
    std::vector<uint64_t> known;
    {
        std::set<uint64_t> k(eh_starts.begin(), eh_starts.end());
        for (auto& [a, _] : fm.sources) k.insert(a);
        known.assign(k.begin(), k.end());
    }
    for (size_t i = 0; i + 1 < words.size(); i++) {
        if ((words[i] & 0xFFFFFC1F) != 0xD65F0000) continue;
        uint64_t s = t0 + 4 * (i + 1);
        uint32_t nx = words[i + 1];
        if (nx == 0 || nx == 0xD503201F || nx == 0xE7FFDEFE || fm.has(s)) continue;
        if (range_lookup(eh, eh_starts, s - 4) >= 0 || range_lookup(eh, eh_starts, s) >= 0) continue;
        size_t k = std::lower_bound(known.begin(), known.end(), s) - known.begin();
        uint64_t lo = k > 0 ? known[k - 1] : t0, hi = k < known.size() ? known[k] : t1;
        bool crossing = false;
        for (uint64_t j = (lo - t0) / 4; j < (hi - t0) / 4; j++) {
            auto t = branch_target((size_t)j);
            uint64_t pc = t0 + 4 * j;
            if (t && lo <= *t && *t < hi && ((pc < s && s <= *t) || (*t < s && s <= pc))) {
                crossing = true;
                break;
            }
        }
        if (!crossing) fm.add(s, ADDR);
    }
    for (auto& [_, t] : sr.refs) {
        if (fm.has(t)) fm.sources[t] |= ADDR;
        else if (!(t & 3) && range_lookup(eh, eh_starts, t) < 0) fm.add(t, ADDR);
    }
    fm.finalise(t1);
    const size_t n = fm.starts.size();

    // 7. Per-function statistics
    std::vector<uint64_t> calls_out(n), callers(n), blr_n(n), br_n(n), svc_n(n), tail_n(n);
    std::unordered_map<long, std::unordered_set<long>> caller_sets;
    for (auto& [pc, t] : sr.calls) {
        long i = fm.containing(pc);
        if (i >= 0) calls_out[i]++;
        long j = fm.containing(t);
        if (j >= 0 && fm.starts[j] == t) caller_sets[j].insert(i);
    }
    for (auto& [j, s] : caller_sets) callers[j] = s.size();
    for (auto& [pc, t] : sr.jumps) {
        long i = fm.containing(pc);
        if (i >= 0 && fm.starts[i] <= t && t < fm.bounds[i]) continue;
        long j = fm.containing(t);
        if (j >= 0 && fm.starts[j] == t && i >= 0) tail_n[i]++;
    }
    for (uint64_t pc : sr.blr)
        if (long i = fm.containing(pc); i >= 0) blr_n[i]++;
    for (auto& [pc, reg] : sr.br) {
        long i = fm.containing(pc);
        if (i >= 0 && !plt.count(fm.starts[i])) br_n[i]++;
    }
    for (auto& [pc, imm] : sr.svc)
        if (long i = fm.containing(pc); i >= 0) svc_n[i]++;

    std::string out = "start\tend\tsize\tsources\tcalls_out\tcallers\ttail_calls\tblr\tbr\tsvc\tname\tshort_name\n";
    for (size_t i = 0; i < n; i++) {
        uint64_t a = fm.starts[i];
        auto it = fm.names.find(a);
        std::string nm = it != fm.names.end() ? it->second : "";
        std::string src;
        for (int k = 0; k < 6; k++)
            if (fm.sources[a] & (1 << k)) src += (src.empty() ? "" : ",") + std::string(src_names[k]);
        out += std::format("0x{:X}\t0x{:X}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n", a, fm.bounds[i], fm.bounds[i] - a, src,
                           calls_out[i], callers[i], tail_n[i], blr_n[i], br_n[i], svc_n[i], nm,
                           nm.empty() ? "" : short_demangle(nm));
    }
    write_text(dir / (name + ".functions.tsv"), out);
    size_t named = fm.names.size();
    std::printf("  %-10s %7zu functions (%zu named)\n", name.c_str(), n, named);
    std::fflush(stdout);
}

}  // namespace

void analyse_code(const fs::path& dir, std::vector<std::string> modules) {
    if (modules.empty()) {
        for (const auto& de : fs::directory_iterator(dir)) {
            std::string f = u8(de.path().filename());
            if (f.size() > 10 && f.ends_with(".image.bin")) modules.push_back(f.substr(0, f.size() - 10));
        }
        std::sort(modules.begin(), modules.end());
    }
    for (const auto& m : modules) analyse_module(dir, m);
}

// ---------------------------------------------------------------- port layout (build_port.py)
std::vector<PortModule> write_layout(const fs::path& analysis, const fs::path& port, const RomfsSource& romfs,
                                     const fs::path& userdata, uint64_t base) {
    std::vector<std::string> names;
    for (const auto& de : fs::directory_iterator(analysis)) {
        std::string f = u8(de.path().filename());
        if (f.size() > 10 && f.ends_with(".image.bin")) names.push_back(f.substr(0, f.size() - 10));
    }
    std::vector<std::string> order;
    for (const char* n : {"rtld", "main"})
        if (std::find(names.begin(), names.end(), n) != names.end()) order.push_back(n);
    std::vector<std::string> subs;
    for (auto& n : names)
        if (n.rfind("subsdk", 0) == 0) subs.push_back(n);
    std::sort(subs.begin(), subs.end());
    order.insert(order.end(), subs.begin(), subs.end());
    if (std::find(names.begin(), names.end(), "sdk") != names.end()) order.push_back("sdk");
    if (order.empty()) throw Error("no analysed modules in " + u8(analysis));

    Json npdm = Json::parse(read_text(analysis / "main.npdm.json"));
    std::string layout = std::format("process 0x{:X} {} {} 0x{}\n", npdm.at("main_thread_stack_size").i,
                                     npdm.at("main_thread_priority").i, npdm.at("main_thread_core").i, npdm.at("program_id").s);
    std::vector<PortModule> mods;
    uint64_t cur = base;
    for (const auto& name : order) {
        Json info = Json::parse(read_text(analysis / (name + ".json")));
        std::map<std::string, const Json*> seg;
        for (const Json& s : info.at("segments").arr) seg[s.at("name").s] = &s;
        const uint64_t text = seg.at("text")->at("mem_offset").i, ro = seg.at("rodata")->at("mem_offset").i,
                       data = seg.at("data")->at("mem_offset").i, size = info.at("image_size").i;
        fs::path image = fs::absolute(analysis / (name + ".image.bin"));
        layout += std::format("module {} 0x{:X} {}\n", name, cur, u8(image.make_preferred()));
        layout += std::format("segment {} 0x{:X} 0x{:X} 5 3\n", name, text, ro - text);
        layout += std::format("segment {} 0x{:X} 0x{:X} 1 3\n", name, ro, data - ro);
        layout += std::format("segment {} 0x{:X} 0x{:X} 3 4\n", name, data, size - data);
        mods.push_back({name, cur, image, fs::absolute(analysis / (name + ".functions.tsv")).make_preferred()});
        cur = (cur + size + 0xFFF) & ~0xFFFull;
    }
    if (!romfs.game.empty()) {
        layout += std::format("romfs-nca 0x{:X} 0x{:X} {}\n", romfs.nca_offset, romfs.nca_size,
                              u8(fs::absolute(romfs.game).make_preferred()));
        layout += "keys " + u8(fs::absolute(romfs.keys).make_preferred()) + "\n";
    } else {
        layout += "romfs " + u8(fs::absolute(romfs.image).make_preferred()) + "\n";
    }
    layout += "data " + u8(fs::absolute(userdata).make_preferred()) + "\n";
    fs::create_directories(port / "gen");
    write_text(port / "layout.txt", layout);

    std::string c = "#include \"b3cpu.h\"\n";
    for (auto& m : mods)
        c += std::format("extern const uint64_t b3_fn_addrs_{0}[]; extern b3_fn const b3_fn_ptrs_{0}[]; extern const uint64_t b3_fn_count_{0};\n", m.name);
    c += "static const B3Module modules[] = {\n";
    for (auto& m : mods) c += std::format("    {{\"{0}\", 0x{1:X}ull, b3_fn_addrs_{0}, b3_fn_ptrs_{0}, &b3_fn_count_{0}}},\n", m.name, m.base);
    c += "};\n";
    c += "B3_GAME_API const B3Module* b3_game_modules(int* count, int* abi_version) {\n";
    c += std::format("    *count = {};\n", mods.size());
    c += "    *abi_version = B3_ABI_VERSION;\n    return modules;\n}\n";
    write_text_if_changed(port / "gen" / "modules.c", c);
    return mods;
}

}  // namespace b3s
