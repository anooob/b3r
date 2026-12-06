#include "util.hpp"

#include <chrono>
#include <cstring>
#include <format>
#include <fstream>

namespace b3s {

fs::path upath(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

std::string u8(const fs::path& p) {
    auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

std::string hex(const uint8_t* p, size_t n, bool upper) {
    static const char* lo = "0123456789abcdef";
    static const char* up = "0123456789ABCDEF";
    const char* d = upper ? up : lo;
    std::string s(n * 2, '0');
    for (size_t i = 0; i < n; i++) {
        s[2 * i] = d[p[i] >> 4];
        s[2 * i + 1] = d[p[i] & 15];
    }
    return s;
}

bool parse_hex(const std::string& s, Bytes& out) {
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    if (s.size() % 2) return false;
    out.clear();
    for (size_t i = 0; i < s.size(); i += 2) {
        int a = nib(s[i]), b = nib(s[i + 1]);
        if (a < 0 || b < 0) return false;
        out.push_back((uint8_t)(a << 4 | b));
    }
    return true;
}

static void need(const Bytes& b, size_t off, size_t n) {
    if (off > b.size() || b.size() - off < n) throw Error(std::format("read of {} bytes at 0x{:X} is out of bounds", n, off));
}
uint8_t rd8(const Bytes& b, size_t off) { need(b, off, 1); return b[off]; }
uint16_t rd16(const Bytes& b, size_t off) { need(b, off, 2); return (uint16_t)(b[off] | (b[off + 1] << 8)); }
uint32_t rd32(const Bytes& b, size_t off) { need(b, off, 4); return rd32(&b[off]); }
uint64_t rd64(const Bytes& b, size_t off) { need(b, off, 8); return rd64(&b[off]); }

// ---- File
File::File(const fs::path& p) : path_(p) {
#ifdef _WIN32
    f_ = _wfopen(p.c_str(), L"rb");
#else
    f_ = std::fopen(p.c_str(), "rb");
#endif
    if (!f_) throw Error("cannot open " + u8(p));
    std::error_code ec;
    size_ = fs::file_size(p, ec);
    if (ec) throw Error("cannot read the size of " + u8(p));
}
File::~File() {
    if (f_) std::fclose(f_);
}
void File::read(uint64_t off, void* dst, size_t n) const {
    if (off > size_ || size_ - off < n) throw Error(std::format("{}: read past the end of the file", u8(path_)));
#ifdef _WIN32
    if (_fseeki64(f_, (int64_t)off, SEEK_SET) != 0) throw Error("seek failed in " + u8(path_));
#else
    if (fseeko(f_, (off_t)off, SEEK_SET) != 0) throw Error("seek failed in " + u8(path_));
#endif
    if (std::fread(dst, 1, n, f_) != n) throw Error("read failed in " + u8(path_));
}
Bytes File::read(uint64_t off, size_t n) const {
    Bytes b(n);
    read(off, b.data(), n);
    return b;
}

Bytes read_file(const fs::path& p) {
    File f(p);
    return f.read(0, (size_t)f.size());
}
std::string read_text(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), {});
}
void write_file(const fs::path& p, const void* data, size_t n) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) throw Error("cannot write " + u8(p));
    f.write((const char*)data, (std::streamsize)n);
    if (!f) throw Error("cannot write " + u8(p));
}
void write_text(const fs::path& p, const std::string& s) { write_file(p, s.data(), s.size()); }
void write_text_if_changed(const fs::path& p, const std::string& s) {
    std::error_code ec;
    if (fs::exists(p, ec) && read_text(p) == s) return;
    write_text(p, s);
}

// ---- Progress
void Progress::operator()(uint64_t done, uint64_t total) {
    double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (start_ < 0) start_ = now;
    if (now - last_ < 0.5 && done != total) return;
    last_ = now;
    double rate = done / std::max(now - start_, 1e-6) / (1024.0 * 1024.0);
    double pct = total ? 100.0 * done / total : 100.0;
    std::fprintf(stderr, "\r  %s: %5.1f%%  %6.2f/%.2f GiB  %6.0f MiB/s", label_.c_str(), pct, done / 1073741824.0,
                 total / 1073741824.0, rate);
    if (done == total) std::fputc('\n', stderr);
    std::fflush(stderr);
}

// ---- JSON
Json& Json::operator[](const std::string& key) {
    if (kind == Null) kind = Obj;
    for (auto& [k, v] : obj)
        if (k == key) return v;
    obj.emplace_back(key, Json());
    return obj.back().second;
}
const Json* Json::find(const std::string& key) const {
    for (auto& [k, v] : obj)
        if (k == key) return &v;
    return nullptr;
}
const Json& Json::at(const std::string& key) const {
    if (const Json* j = find(key)) return *j;
    throw Error("JSON: missing key " + key);
}

// Python's json encoder with ensure_ascii=True.
static void dump_string(std::string& o, const std::string& s) {
    o += '"';
    for (size_t i = 0; i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        uint32_t cp;
        int len;
        if (c < 0x80) cp = c, len = 1;
        else if ((c & 0xE0) == 0xC0) cp = c & 0x1F, len = 2;
        else if ((c & 0xF0) == 0xE0) cp = c & 0x0F, len = 3;
        else if ((c & 0xF8) == 0xF0) cp = c & 0x07, len = 4;
        else cp = 0xFFFD, len = 1;
        if (len > 1) {
            if (i + len > s.size()) cp = 0xFFFD, len = 1;
            else
                for (int k = 1; k < len; k++) {
                    unsigned char cc = (unsigned char)s[i + k];
                    if ((cc & 0xC0) != 0x80) { cp = 0xFFFD; len = 1; break; }
                    cp = (cp << 6) | (cc & 0x3F);
                }
        }
        i += len;
        switch (cp) {
        case '"': o += "\\\""; continue;
        case '\\': o += "\\\\"; continue;
        case '\n': o += "\\n"; continue;
        case '\r': o += "\\r"; continue;
        case '\t': o += "\\t"; continue;
        case '\b': o += "\\b"; continue;
        case '\f': o += "\\f"; continue;
        default: break;
        }
        if (cp >= 0x20 && cp < 0x7F) o += (char)cp;
        else if (cp < 0x10000) o += std::format("\\u{:04x}", cp);
        else {
            uint32_t v = cp - 0x10000;
            o += std::format("\\u{:04x}\\u{:04x}", 0xD800 + (v >> 10), 0xDC00 + (v & 0x3FF));
        }
    }
    o += '"';
}

static void dump_value(std::string& o, const Json& j, int indent) {
    switch (j.kind) {
    case Json::Null: o += "null"; return;
    case Json::Bool: o += j.b ? "true" : "false"; return;
    case Json::Int: o += std::to_string(j.i); return;
    case Json::Str: dump_string(o, j.s); return;
    case Json::Arr:
        if (j.arr.empty()) { o += "[]"; return; }
        o += "[\n";
        for (size_t k = 0; k < j.arr.size(); k++) {
            o.append(indent + 2, ' ');
            dump_value(o, j.arr[k], indent + 2);
            o += k + 1 < j.arr.size() ? ",\n" : "\n";
        }
        o.append(indent, ' ');
        o += ']';
        return;
    case Json::Obj:
        if (j.obj.empty()) { o += "{}"; return; }
        o += "{\n";
        for (size_t k = 0; k < j.obj.size(); k++) {
            o.append(indent + 2, ' ');
            dump_string(o, j.obj[k].first);
            o += ": ";
            dump_value(o, j.obj[k].second, indent + 2);
            o += k + 1 < j.obj.size() ? ",\n" : "\n";
        }
        o.append(indent, ' ');
        o += '}';
        return;
    }
}

std::string Json::dump() const {
    std::string o;
    dump_value(o, *this, 0);
    return o + "\n";
}

namespace {
struct Parser {
    const std::string& t;
    size_t p = 0;
    [[noreturn]] void fail(const char* what) { throw Error(std::format("JSON: {} at offset {}", what, p)); }
    void ws() {
        while (p < t.size() && (t[p] == ' ' || t[p] == '\n' || t[p] == '\r' || t[p] == '\t')) p++;
    }
    bool lit(const char* s) {
        size_t n = std::strlen(s);
        if (t.compare(p, n, s) == 0) { p += n; return true; }
        return false;
    }
    std::string str() {
        if (t[p] != '"') fail("expected a string");
        p++;
        std::string o;
        while (p < t.size() && t[p] != '"') {
            char c = t[p++];
            if (c != '\\') { o += c; continue; }
            if (p >= t.size()) fail("bad escape");
            char e = t[p++];
            switch (e) {
            case 'n': o += '\n'; break;
            case 'r': o += '\r'; break;
            case 't': o += '\t'; break;
            case 'b': o += '\b'; break;
            case 'f': o += '\f'; break;
            case 'u': {
                if (p + 4 > t.size()) fail("bad \\u escape");
                uint32_t cp = (uint32_t)std::stoul(t.substr(p, 4), nullptr, 16);
                p += 4;
                if (cp < 0x80) o += (char)cp;
                else if (cp < 0x800) { o += (char)(0xC0 | cp >> 6); o += (char)(0x80 | (cp & 0x3F)); }
                else { o += (char)(0xE0 | cp >> 12); o += (char)(0x80 | ((cp >> 6) & 0x3F)); o += (char)(0x80 | (cp & 0x3F)); }
                break;
            }
            default: o += e; break;
            }
        }
        if (p >= t.size()) fail("unterminated string");
        p++;
        return o;
    }
    Json value() {
        ws();
        if (p >= t.size()) fail("unexpected end");
        char c = t[p];
        if (c == '{') {
            p++;
            Json j = Json::object();
            ws();
            if (t[p] == '}') { p++; return j; }
            for (;;) {
                ws();
                std::string k = str();
                ws();
                if (t[p] != ':') fail("expected ':'");
                p++;
                j.obj.emplace_back(k, value());
                ws();
                if (t[p] == ',') { p++; continue; }
                if (t[p] == '}') { p++; return j; }
                fail("expected ',' or '}'");
            }
        }
        if (c == '[') {
            p++;
            Json j = Json::array();
            ws();
            if (t[p] == ']') { p++; return j; }
            for (;;) {
                j.arr.push_back(value());
                ws();
                if (t[p] == ',') { p++; continue; }
                if (t[p] == ']') { p++; return j; }
                fail("expected ',' or ']'");
            }
        }
        if (c == '"') return Json(str());
        if (lit("true")) return Json(true);
        if (lit("false")) return Json(false);
        if (lit("null")) return Json();
        size_t s = p;
        if (t[p] == '-') p++;
        while (p < t.size() && t[p] >= '0' && t[p] <= '9') p++;
        if (p == s) fail("unexpected character");
        return Json((int64_t)std::stoll(t.substr(s, p - s)));
    }
};
}  // namespace

Json Json::parse(const std::string& text) {
    Parser ps{text};
    Json j = ps.value();
    ps.ws();
    if (ps.p != text.size()) ps.fail("trailing data");
    return j;
}

}  // namespace b3s
