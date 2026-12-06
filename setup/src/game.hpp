// What a game file is (title, version, game/update/DLC) and whether it is a supported build.
#pragma once
#include <optional>
#include <string>
#include <vector>

#include "nca.hpp"

namespace b3s {

// Content meta (the .cnmt inside the NSP's Meta NCA): what the package is.
struct ContentRecord {
    std::string id;  // 32 hex digits, lower case
    uint64_t size = 0;
    uint8_t type = 0;  // 0 Meta, 1 Program, 2 Data, 3 Control, 4 HtmlDocument, 5 LegalInformation
};
struct ContentMeta {
    enum Type : uint8_t { Unknown = 0, Application = 0x80, Patch = 0x81, AddOn = 0x82, Delta = 0x83 };
    uint64_t title_id = 0;
    std::optional<uint32_t> version;  // unknown when only the title ID could be read
    uint8_t type = Unknown;           // a SystemProgram etc. keeps its raw value
    uint64_t application_id = 0;      // the base game (for an update or DLC: the game it belongs to)
    std::vector<ContentRecord> contents;
    std::string source;  // where this came from: "content meta", "cnmt.xml", "NCA header", "ticket"
};

ContentMeta parse_cnmt(const Bytes& cnmt);
ContentMeta parse_cnmt_xml(const std::string& xml);
ContentMeta meta_from_title_id(uint64_t title_id, const std::string& source);  // type guessed from the ID
std::string describe(const ContentMeta& m);  // "update v65536 for 01004A4010FEA000", ...

// Everything that can be read about the packages in the file. `keys` may be null; then only the
// plaintext .cnmt.xml and ticket names are used.
std::vector<ContentMeta> identify(const File& f, const std::vector<Pfs0Entry>& entries, const Keys* keys);

// Why a file is not a supported build, in words for the user (pure: unit-tested).
std::string mismatch_message(const std::vector<ContentMeta>& found, const std::vector<Manifest>& manifests, bool have_keys);

struct GameFile {
    std::unique_ptr<File> file;
    std::vector<Pfs0Entry> entries;
    const Manifest* manifest = nullptr;
    const Pfs0Entry* program = nullptr;  // the Program NCA
    bool official_program_name = true;   // false: found through the content meta (renamed NCA)
    std::vector<ContentMeta> metas;      // filled when the quick match by content ID failed
};

// Opens a game file and finds the supported build in it. Throws an Error that says what the file
// is instead (XCI, NSZ, update, DLC, another game or version, ...) when it is not supported.
GameFile open_game_file(const fs::path& path, const std::vector<Manifest>& manifests, const Keys* keys);

}  // namespace b3s
