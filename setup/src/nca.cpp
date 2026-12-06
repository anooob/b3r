#include "nca.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <format>

namespace b3s {

// ---------------------------------------------------------------- prod.keys
fs::path default_keys_path() {
#ifdef _WIN32
    const char* home = std::getenv("USERPROFILE");
#else
    const char* home = std::getenv("HOME");
#endif
    return upath(home ? home : ".") / ".switch" / "prod.keys";
}

const char* firmware_for_master_key(int i) {
    static const char* fw[] = {"1.0.0",  "3.0.0",  "3.0.1",  "4.0.0",  "5.0.0",  "6.0.0",  "6.2.0",
                               "7.0.0",  "8.1.0",  "9.0.0",  "9.1.0",  "12.1.0", "13.0.0", "14.0.0",
                               "15.0.0", "16.0.0", "17.0.0", "18.0.0", "19.0.0", "20.0.0"};
    return i >= 0 && i < (int)std::size(fw) ? fw[i] : "a newer version";
}

Keys Keys::load(const fs::path& p) {
    std::error_code ec;
    if (!fs::exists(p, ec))
        throw KeyError("prod.keys not found at " + u8(p) + ". Dump it from your own console (e.g. with Lockpick_RCM) and select it.");
    if (!fs::is_regular_file(p, ec)) throw KeyError(u8(p) + " is not a file. Select your prod.keys file.");
    if (fs::file_size(p, ec) > (1 << 20)) throw KeyError(u8(p) + " is too large to be a prod.keys file.");
    std::string text;
    try {
        text = read_text(p);
    } catch (const Error& e) {
        throw KeyError(std::string("cannot read prod.keys: ") + e.what());
    }
    Keys k = from_text(text, p);
    if (k.k_.empty()) throw KeyError(u8(p) + " is not a prod.keys file: there are no keys in it.");
    // title.keys: "<32-hex rights ID> = <title key>" lines only.
    if (std::all_of(k.k_.begin(), k.k_.end(), [](const auto& kv) {
            Bytes b;
            return kv.first.size() == 32 && parse_hex(kv.first, b);
        }))
        throw KeyError(u8(p) + " is a title.keys file, not prod.keys. Select prod.keys, which Lockpick_RCM writes next to it.");
    return k;
}

Keys Keys::from_text(const std::string& text, const fs::path& p) {
    Keys k;
    k.path_ = p;
    std::string line;
    size_t i = 0;
    while (i <= text.size()) {
        size_t e = text.find('\n', i);
        if (e == std::string::npos) e = text.size();
        line = text.substr(i, e - i);
        i = e + 1;
        auto trim = [](std::string s) {
            size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
            return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
        };
        line = trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string name = trim(line.substr(0, eq)), value = trim(line.substr(eq + 1));
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        Bytes b;
        if (!value.empty() && parse_hex(value, b)) k.k_[name] = std::move(b);
    }
    return k;
}

const Bytes* Keys::get(const std::string& name) const {
    auto it = k_.find(name);
    return it == k_.end() ? nullptr : &it->second;
}

namespace {
// hactool's generate_kek: kek = D(master, kek_seed); src_kek = D(kek, src); key = D(src_kek, key_seed).
void generate_kek(const uint8_t* src, const uint8_t* master, const uint8_t* kek_seed, const uint8_t* key_seed, uint8_t* out) {
    uint8_t kek[16], src_kek[16];
    Aes128(master).decrypt_block(kek_seed, kek);
    Aes128(kek).decrypt_block(src, src_kek);
    Aes128(src_kek).decrypt_block(key_seed, out);
}
}  // namespace

std::optional<Bytes> Keys::derived_header_key() const {
    const Bytes *mk = get("master_key_00"), *kek_seed = get("aes_kek_generation_source"), *key_seed = get("aes_key_generation_source"),
                *hks = get("header_kek_source"), *hs = get("header_key_source");
    if (!mk || !kek_seed || !key_seed || !hks || !hs || mk->size() != 16 || kek_seed->size() != 16 || key_seed->size() != 16 ||
        hks->size() != 16 || hs->size() != 32)
        return std::nullopt;
    uint8_t kek[16];
    generate_kek(hks->data(), mk->data(), kek_seed->data(), key_seed->data(), kek);
    Bytes out(*hs);
    Aes128(kek).ecb_decrypt(out.data(), out.size());
    return out;
}

std::optional<Bytes> Keys::derived_key_area_key(int master_index, int kak_index) const {
    static const char* kinds[3] = {"application", "ocean", "system"};
    if (kak_index < 0 || kak_index > 2) return std::nullopt;
    const Bytes* mk = get(std::format("master_key_{:02x}", master_index));
    const Bytes *kek_seed = get("aes_kek_generation_source"), *key_seed = get("aes_key_generation_source");
    const Bytes* src = get(std::format("key_area_key_{}_source", kinds[kak_index]));
    if (!mk || !kek_seed || !key_seed || !src || mk->size() != 16 || kek_seed->size() != 16 || key_seed->size() != 16 || src->size() != 16)
        return std::nullopt;
    Bytes out(16);
    generate_kek(src->data(), mk->data(), kek_seed->data(), key_seed->data(), out.data());
    return out;
}

std::vector<std::string> Keys::problems(int key_generation) const {
    std::vector<std::string> p;
    auto bad_length = [&](const std::string& name, size_t want) -> bool {
        const Bytes* k = get(name);
        if (!k || k->size() == want) return false;
        p.push_back(std::format("{} has {} hex digits instead of {} (the line is cut off or damaged)", name, 2 * k->size(), 2 * want));
        return true;
    };
    // Header key: decrypts every NCA header.
    if (!get("header_key")) {
        p.push_back("header_key is missing");
    } else if (!bad_length("header_key", 32)) {
        if (auto d = derived_header_key(); d && *d != *get("header_key"))
            p.push_back("header_key does not match the one derived from master_key_00 and header_key_source (one of them is wrong)");
    }
    // Key area key of this generation: decrypts the content keys of the NCA.
    const int master = std::max(key_generation - 1, 0);
    const std::string gen = std::format("{:02x}", master), kak = "key_area_key_application_" + gen, mk = "master_key_" + gen;
    const bool bad_kak = bad_length(kak, 16), bad_mk = bad_length(mk, 16);
    if (bad_kak || bad_mk) return p;
    if (const Bytes* k = get(kak)) {
        if (auto d = derived_key_area_key(master, 0); d && *d != *k)
            p.push_back(std::format("{} does not match the one derived from {} (one of them is wrong)", kak, mk));
    } else if (!get(mk)) {
        p.push_back(std::format("{} is missing: this game needs the keys of firmware {} or newer. Dump prod.keys again from a "
                                "console updated to at least that firmware.",
                                mk, firmware_for_master_key(master)));
    } else if (!derived_key_area_key(master, 0)) {
        std::string miss;
        for (const char* n : {"aes_kek_generation_source", "aes_key_generation_source", "key_area_key_application_source"})
            if (!get(n) || get(n)->size() != 16) miss += (miss.empty() ? "" : ", ") + std::string(n);
        p.push_back(std::format("{} is there, but {} (needed with it) {} missing", mk, miss, miss.find(',') == std::string::npos ? "is" : "are"));
    }
    return p;
}

void Keys::check(int key_generation) const {
    auto p = problems(key_generation);
    if (p.empty()) return;
    std::string s = "prod.keys (" + u8(path_) + ") cannot be used: ";
    for (size_t i = 0; i < p.size(); i++) s += (i ? "; " : "") + p[i];
    throw KeyError(s.ends_with('.') ? s : s + ".");
}

bool Keys::header_key_confirmed() const {
    auto d = derived_header_key();
    return d && get("header_key") && *d == *get("header_key");
}

const Bytes& Keys::header_key() const {
    const Bytes* k = get("header_key");
    if (!k) throw KeyError("header_key is missing from prod.keys (" + u8(path_) + ")");
    if (k->size() != 32) throw KeyError("header_key in prod.keys (" + u8(path_) + ") has the wrong length");
    return *k;
}

Bytes Keys::key_area_key(int master_index, int kak_index) const {
    static const char* kinds[3] = {"application", "ocean", "system"};
    if (kak_index < 0 || kak_index > 2) throw Error(std::format("unknown key area key index {}", kak_index));
    const std::string gen = std::format("{:02x}", master_index), kind = kinds[kak_index];
    if (const Bytes* k = get(std::format("key_area_key_{}_{}", kind, gen)); k && k->size() == 16) return *k;
    // Derived from the master key, like hactool.
    if (auto d = derived_key_area_key(master_index, kak_index)) return *d;
    throw KeyError(std::format("prod.keys has neither key_area_key_{0}_{1} nor master_key_{1} with the key sources needed "
                               "to derive it",
                               kind, gen));
}

// ---------------------------------------------------------------- PFS0
std::vector<Pfs0Entry> read_pfs0(const ReadFn& read, uint64_t size, const std::string& what) {
    uint8_t hdr[16];
    if (size < 16) throw Error(what + ": not a PFS0/NSP file");
    read(0, hdr, 16);
    if (std::memcmp(hdr, "PFS0", 4) != 0) throw Error(what + ": not a PFS0/NSP file");
    uint32_t count = rd32(hdr + 4), strtab_size = rd32(hdr + 8);
    if (count > 0x10000 || strtab_size > 0x100000) throw Error(std::format("{}: implausible PFS0 header ({} files)", what, count));
    uint64_t table_end = 16 + 0x18ull * count + strtab_size;
    if (table_end > size) throw Error(what + ": truncated PFS0 header");
    Bytes t(0x18ull * count + strtab_size);
    read(16, t.data(), t.size());
    std::vector<Pfs0Entry> out;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t off = rd64(&t[0x18 * i]), sz = rd64(&t[0x18 * i + 8]);
        uint32_t name_off = rd32(&t[0x18 * i + 16]);
        const char* strtab = (const char*)&t[0x18ull * count];
        std::string name;
        for (uint32_t k = name_off; k < strtab_size && strtab[k]; k++) name += strtab[k];
        Pfs0Entry e{name, table_end + off, sz};
        if (e.offset > size || size - e.offset < e.size) throw Error(std::format("{}: entry {} extends past end of file", what, name));
        out.push_back(e);
    }
    return out;
}

std::vector<Pfs0Entry> read_pfs0(const File& f) {
    return read_pfs0([&](uint64_t o, void* d, size_t n) { f.read(o, d, n); }, f.size(), u8(f.path()));
}

// ---------------------------------------------------------------- manifests
const Json* Manifest::content(const std::string& type) const {
    for (const Json& c : j.at("contents").arr)
        if (c.at("type").s == type) return &c;
    return nullptr;
}

fs::path find_manifest_dir(const fs::path& exe_dir) {
    fs::path d = exe_dir;
    for (int i = 0; i < 5 && !d.empty(); i++, d = d.parent_path()) {
        std::error_code ec;
        if (fs::is_directory(d / "manifests", ec)) return d / "manifests";
        if (d.parent_path() == d) break;
    }
    return {};
}

std::vector<Manifest> load_manifests(const fs::path& dir) {
    std::vector<Manifest> out;
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) return out;
    std::vector<fs::path> files;
    for (const auto& de : fs::directory_iterator(dir))
        if (de.path().extension() == ".json") files.push_back(de.path());
    std::sort(files.begin(), files.end());
    for (const auto& p : files) out.push_back(Manifest{p, Json::parse(read_text(p))});
    return out;
}

std::optional<std::string> nca_id(const std::string& name) {
    std::string b = name;
    std::transform(b.begin(), b.end(), b.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    for (const char* sfx : {".cnmt.nca", ".nca", ".ncz"}) {
        size_t n = std::strlen(sfx);
        if (b.size() > n && b.compare(b.size() - n, n, sfx) == 0) return b.substr(0, b.size() - n);
    }
    return std::nullopt;
}

const Pfs0Entry* find_entry(const Json& content, const std::vector<Pfs0Entry>& entries) {
    for (const auto& e : entries)
        if (nca_id(e.name) == content.at("id").s) return &e;
    return nullptr;
}

const Manifest* match_manifest(const std::vector<Manifest>& ms, const std::vector<Pfs0Entry>& entries) {
    for (const auto& m : ms)
        for (const Json& c : m.j.at("contents").arr)
            if (c.at("type").s == "Program")
                if (const Pfs0Entry* e = find_entry(c, entries); e && (int64_t)e->size == c.at("size").i) return &m;
    return nullptr;
}

// ---------------------------------------------------------------- NCA
Nca::Nca(const File& f, uint64_t base, uint64_t size, const Keys& keys, bool header_only) : f_(f), base_(base), size_(size) {
    (void)size_;
    if (size < 0xC00) throw Error("NCA too small");
    hdr_ = f.read(base, 0xC00);
    xts_decrypt_nintendo(keys.header_key().data(), hdr_.data(), hdr_.size(), 0, 0x200);
    if (std::memcmp(&hdr_[0x200], "NCA3", 4) != 0) {
        if (std::memcmp(&hdr_[0x200], "NCA2", 4) == 0) throw Error("NCA2 content is not supported");
        if (keys.header_key_confirmed())
            throw Error("an NCA header does not decrypt although header_key is right: the game file is damaged");
        throw KeyError("the game file does not decrypt with header_key from prod.keys (" + u8(keys.path()) +
                       "): the key is wrong, or the game file is damaged");
    }
    for (int i = 0; i < 4; i++) {
        uint64_t start = rd32(hdr_, 0x240 + 16 * i) * 0x200ull, end = rd32(hdr_, 0x244 + 16 * i) * 0x200ull;
        if (!start && !end) continue;
        if (end < start || end > size) throw Error(std::format("NCA section {} lies outside the file", i));
        NcaSection s{};
        s.index = i;
        s.offset = start;
        s.size = end - start;
        s.fs_header.assign(hdr_.begin() + 0x400 + 0x200 * i, hdr_.begin() + 0x600 + 0x200 * i);
        uint8_t h[32];
        Sha256 sh;
        sh.update(s.fs_header.data(), s.fs_header.size());
        sh.final(h);
        if (std::memcmp(h, &hdr_[0x280 + 0x20 * i], 32) != 0)
            throw Error(std::format("NCA section {} header fails its hash check (damaged dump)", i));
        s.fs_type = s.fs_header[2];
        s.hash_type = s.fs_header[3];
        s.enc_type = s.fs_header[4];
        for (int j = 0; j < 8; j++) s.ctr_hi[j] = s.fs_header[0x140 + 7 - j];
        sections_.push_back(std::move(s));
    }
    if (header_only) return;
    if (has_rights_id())
        throw Error("this dump uses titlekey encryption (eShop-style NSP), which is not supported yet");
    int kg = key_generation(), master = kg > 0 ? kg - 1 : 0;
    Bytes kak = keys.key_area_key(master, hdr_[0x207]);
    uint8_t area[64];
    std::memcpy(area, &hdr_[0x300], 64);
    Aes128(kak.data()).ecb_decrypt(area, 64);
    ctr_key_.emplace(area + 0x20);  // key 2: AES-CTR sections

    // Prove the key: the first encrypted PFS0 section's hash table must match its master hash.
    // A wrong master key or key area key gives random data here.
    for (const auto& s : sections_) {
        if (s.fs_type != 1 || s.hash_type != 2 || s.enc_type != 3) continue;
        const uint64_t table_off = rd64(s.fs_header, 0x30), table_size = rd64(s.fs_header, 0x38);
        if (!table_size || table_size > (16u << 20)) break;
        Bytes table = read(s, table_off, (size_t)table_size);
        uint8_t d[32];
        Sha256 sh;
        sh.update(table.data(), table.size());
        sh.final(d);
        if (std::memcmp(d, &s.fs_header[0x08], 32) != 0) {
            const std::string gen = std::format("{:02x}", master);
            throw KeyError(std::format("the game's content does not decrypt with prod.keys ({}): master_key_{} or "
                                       "key_area_key_application_{} is wrong, or the game file is damaged",
                                       u8(keys.path()), gen, gen));
        }
        break;
    }
}

int Nca::key_generation() const { return std::max(hdr_[0x206], hdr_[0x220]); }

bool Nca::has_rights_id() const {
    for (int i = 0; i < 16; i++)
        if (hdr_[0x230 + i]) return true;
    return false;
}

const NcaSection* Nca::find_section(uint8_t fs_type, uint8_t hash_type) const {
    for (const auto& s : sections_)
        if (s.fs_type == fs_type && s.hash_type == hash_type) return &s;
    return nullptr;
}

void Nca::read(const NcaSection& s, uint64_t off, uint8_t* dst, size_t n) const {
    if (off > s.size || s.size - off < n) throw Error(std::format("read outside NCA section {}", s.index));
    const uint64_t at = s.offset + off;
    if (s.enc_type == 1) {  // not encrypted
        f_.read(base_ + at, dst, n);
        return;
    }
    if (s.enc_type != 3) throw Error(std::format("NCA section {} uses encryption type {}, which is not supported", s.index, s.enc_type));
    if (!ctr_key_) throw Error("the NCA was opened for its header only");
    const uint64_t aligned = at & ~15ull, pad = at - aligned;
    if (!pad) {
        f_.read(base_ + at, dst, n);
        ctr_key_->ctr_xor(s.ctr_hi, at / 16, dst, n);
        return;
    }
    Bytes tmp(pad + n);
    f_.read(base_ + aligned, tmp.data(), tmp.size());
    ctr_key_->ctr_xor(s.ctr_hi, aligned / 16, tmp.data(), tmp.size());
    std::memcpy(dst, tmp.data() + pad, n);
}

Bytes Nca::read(const NcaSection& s, uint64_t off, size_t n) const {
    Bytes b(n);
    read(s, off, b.data(), n);
    return b;
}

std::map<std::string, Bytes> Nca::read_exefs() const {
    const NcaSection* s = find_section(1, 2);
    if (!s) throw Error("the Program NCA has no ExeFS");
    return read_pfs0_files(*s);
}

std::map<std::string, Bytes> Nca::read_pfs0_files(const NcaSection& sec) const {
    const NcaSection* s = &sec;  // PFS0 with a SHA-256 hash table
    const Bytes& h = s->fs_header;
    const uint32_t block = rd32(h, 0x28), layers = rd32(h, 0x2C);
    const uint64_t table_off = rd64(h, 0x30), table_size = rd64(h, 0x38);
    const uint64_t pfs_off = rd64(h, 0x40), pfs_size = rd64(h, 0x48);
    if (s->fs_type != 1 || s->hash_type != 2 || layers != 2 || !block || pfs_size > (1ull << 31))
        throw Error("unexpected PFS0 hash layout");
    Bytes table = read(*s, table_off, (size_t)table_size);
    uint8_t d[32];
    {
        Sha256 sh;
        sh.update(table.data(), table.size());
        sh.final(d);
    }
    if (std::memcmp(d, &h[0x08], 32) != 0) throw Error("PFS0 hash table check failed (damaged dump or wrong keys)");
    Bytes pfs = read(*s, pfs_off, (size_t)pfs_size);
    for (uint64_t k = 0, o = 0; o < pfs_size; k++, o += block) {
        if (32 * (k + 1) > table.size()) throw Error("PFS0 hash table too short");
        Sha256 sh;
        sh.update(pfs.data() + o, (size_t)std::min<uint64_t>(block, pfs_size - o));
        sh.final(d);
        if (std::memcmp(d, &table[32 * k], 32) != 0)
            throw Error(std::format("PFS0 block {} fails its hash check (damaged dump or wrong keys)", k));
    }
    std::map<std::string, Bytes> files;
    for (const auto& e : read_pfs0([&](uint64_t o, void* dst, size_t n) { std::memcpy(dst, pfs.data() + o, n); }, pfs.size(), "PFS0 section"))
        files[e.name] = Bytes(pfs.begin() + (ptrdiff_t)e.offset, pfs.begin() + (ptrdiff_t)(e.offset + e.size));
    return files;
}

std::pair<uint64_t, uint64_t> Nca::romfs_region(const NcaSection& s) const {
    const Bytes& h = s.fs_header;
    if (std::memcmp(&h[0x08], "IVFC", 4) != 0) throw Error("the RomFS section has no IVFC header");
    uint32_t layers = rd32(h, 0x14);
    if (layers < 2 || layers > 7) throw Error(std::format("unexpected IVFC layer count {}", layers));
    size_t lvl = 0x18 + 0x18 * (layers - 2);  // the last level holds the data
    return {rd64(h, lvl), rd64(h, lvl + 8)};
}

}  // namespace b3s
