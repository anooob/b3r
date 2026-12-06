// The user's dump: prod.keys, PFS0 containers (NSP, ExeFS), known-build manifests and NCA
// decryption. Key values never leave this module: nothing here prints or writes them.
#pragma once
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "crypto.hpp"
#include "util.hpp"

namespace b3s {

// ---- prod.keys
// A problem with the user's prod.keys (missing, not a key file, a key missing or wrong), as
// opposed to a problem with the game file. b3setup exits with code 3 for these.
struct KeyError : Error {
    using Error::Error;
};

class Keys {
public:
    // Throws KeyError if the file is missing, unreadable, or not a prod.keys file.
    static Keys load(const fs::path& p);
    static Keys from_text(const std::string& text, const fs::path& p = "prod.keys");  // for tests
    const fs::path& path() const { return path_; }
    const Bytes* get(const std::string& name) const;
    // What is wrong with the file for content of this NCA key generation, in words; empty if
    // nothing. Checks that the keys are there with the right lengths and, where the file also has
    // what a key is derived from, that the two agree.
    std::vector<std::string> problems(int key_generation) const;
    void check(int key_generation) const;  // throws KeyError with problems()
    // Key-area key: key_area_key_<application|ocean|system>_XX, or derived from master_key_XX.
    Bytes key_area_key(int master_index, int kak_index) const;
    const Bytes& header_key() const;
    // true: header_key was checked against the one derived from master_key_00 and the sources.
    bool header_key_confirmed() const;

private:
    std::optional<Bytes> derived_header_key() const;
    std::optional<Bytes> derived_key_area_key(int master_index, int kak_index) const;
    fs::path path_;
    std::map<std::string, Bytes> k_;
};
const char* firmware_for_master_key(int master_index);  // "9.1.0" for master_key_0a
fs::path default_keys_path();  // ~/.switch/prod.keys

// ---- PFS0 (PartitionFS): NSP files and ExeFS
struct Pfs0Entry {
    std::string name;
    uint64_t offset;  // from the start of the container
    uint64_t size;
};
using ReadFn = std::function<void(uint64_t off, void* dst, size_t n)>;
std::vector<Pfs0Entry> read_pfs0(const ReadFn& read, uint64_t container_size, const std::string& what);
std::vector<Pfs0Entry> read_pfs0(const File& f);

// ---- manifests/ (hashes of supported builds)
struct Manifest {
    fs::path path;
    Json j;
    std::string title() const { return j.at("title").s; }
    std::string title_id() const { return j.at("title_id").s; }
    int64_t version() const { return j.at("version").i; }
    int key_generation() const { return j.find("key_generation") ? (int)j.at("key_generation").i : 0; }
    const Json* content(const std::string& type) const;
};
fs::path find_manifest_dir(const fs::path& exe_dir);  // manifests/ next to the exe or in a parent
std::vector<Manifest> load_manifests(const fs::path& dir);
std::optional<std::string> nca_id(const std::string& entry_name);
// The manifest whose Program NCA is in the container (by content id and size).
const Manifest* match_manifest(const std::vector<Manifest>& ms, const std::vector<Pfs0Entry>& entries);
const Pfs0Entry* find_entry(const Json& content, const std::vector<Pfs0Entry>& entries);

// ---- NCA
struct NcaSection {
    int index;
    uint64_t offset, size;  // in the NCA
    Bytes fs_header;        // 0x200 bytes, plaintext
    uint8_t fs_type, hash_type, enc_type;
    uint8_t ctr_hi[8];
};

class Nca {
public:
    // The NCA lies at [base, base + size) of `f`. Decrypts and checks the header. With
    // `header_only` only header_key is needed (title ID, content type), and sections cannot be read.
    Nca(const File& f, uint64_t base, uint64_t size, const Keys& keys, bool header_only = false);
    uint8_t content_type() const { return hdr_[0x205]; }
    int key_generation() const;
    uint64_t program_id() const { return rd64(hdr_, 0x210); }
    bool has_rights_id() const;
    const std::vector<NcaSection>& sections() const { return sections_; }
    const NcaSection* find_section(uint8_t fs_type, uint8_t hash_type) const;
    // Decrypted bytes of a section, from `off` (relative to the section start).
    void read(const NcaSection& s, uint64_t off, uint8_t* dst, size_t n) const;  // throws if header_only
    Bytes read(const NcaSection& s, uint64_t off, size_t n) const;

    // A PFS0 section's files, with its SHA-256 hash table checked (ExeFS, the Meta NCA's cnmt).
    std::map<std::string, Bytes> read_pfs0_files(const NcaSection& s) const;
    std::map<std::string, Bytes> read_exefs() const;
    // RomFS: where the RomFS image (the IVFC data level) lies inside its section.
    std::pair<uint64_t, uint64_t> romfs_region(const NcaSection& s) const;

private:
    const File& f_;
    uint64_t base_, size_;  // where the NCA lies in the file
    Bytes hdr_;  // 0xC00 bytes, plaintext
    std::vector<NcaSection> sections_;
    std::optional<Aes128> ctr_key_;
};

}  // namespace b3s
