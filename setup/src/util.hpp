// Small helpers for b3setup: files, UTF-8 paths, hex, little-endian reads, a JSON writer that
// matches Python's json.dump(indent=2) and a minimal JSON reader (manifests).
#pragma once
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace b3s {

namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// ---- paths and text
fs::path upath(const std::string& utf8);
std::string u8(const fs::path& p);
std::string hex(const uint8_t* p, size_t n, bool upper = false);
inline std::string hex(const Bytes& b, bool upper = false) { return hex(b.data(), b.size(), upper); }
bool parse_hex(const std::string& s, Bytes& out);  // false on odd length or non-hex characters

// ---- little-endian reads (bounds-checked)
uint8_t rd8(const Bytes& b, size_t off);
uint16_t rd16(const Bytes& b, size_t off);
uint32_t rd32(const Bytes& b, size_t off);
uint64_t rd64(const Bytes& b, size_t off);
inline uint32_t rd32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
inline uint64_t rd64(const uint8_t* p) { return rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

// ---- files
// A read-only file with 64-bit positional reads.
class File {
public:
    explicit File(const fs::path& p);
    ~File();
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    uint64_t size() const { return size_; }
    void read(uint64_t off, void* dst, size_t n) const;  // throws on short reads
    Bytes read(uint64_t off, size_t n) const;
    const fs::path& path() const { return path_; }

private:
    fs::path path_;
    std::FILE* f_ = nullptr;
    uint64_t size_ = 0;
};

Bytes read_file(const fs::path& p);
std::string read_text(const fs::path& p);  // "" if missing
void write_file(const fs::path& p, const void* data, size_t n);
inline void write_file(const fs::path& p, const Bytes& b) { write_file(p, b.data(), b.size()); }
void write_text(const fs::path& p, const std::string& s);
void write_text_if_changed(const fs::path& p, const std::string& s);

// ---- progress lines ("  label:  12.3%  1.23/14.80 GiB  950 MiB/s"), at most twice a second
class Progress {
public:
    explicit Progress(std::string label) : label_(std::move(label)) {}
    void operator()(uint64_t done, uint64_t total);

private:
    std::string label_;
    double start_ = -1, last_ = -1;
};

// ---- JSON
struct Json {
    enum Kind { Null, Bool, Int, Str, Arr, Obj } kind = Null;
    bool b = false;
    int64_t i = 0;
    std::string s;
    std::vector<Json> arr;
    std::vector<std::pair<std::string, Json>> obj;  // insertion order, like a Python dict

    Json() = default;
    Json(std::nullptr_t) {}
    Json(bool v) : kind(Bool), b(v) {}
    Json(int v) : kind(Int), i(v) {}
    Json(unsigned v) : kind(Int), i(v) {}
    Json(int64_t v) : kind(Int), i(v) {}
    Json(uint64_t v) : kind(Int), i((int64_t)v) {}
    Json(const char* v) : kind(Str), s(v) {}
    Json(std::string v) : kind(Str), s(std::move(v)) {}
    static Json array() { Json j; j.kind = Arr; return j; }
    static Json object() { Json j; j.kind = Obj; return j; }

    Json& operator[](const std::string& key);  // object: insert or replace (keeps position)
    const Json* find(const std::string& key) const;
    const Json& at(const std::string& key) const;  // throws if missing
    void push(Json v) { arr.push_back(std::move(v)); }

    // Python json.dump(obj, f, indent=2) followed by "\n" (ensure_ascii escaping included).
    std::string dump() const;
    static Json parse(const std::string& text);  // throws Error
};

}  // namespace b3s
