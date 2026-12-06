#include "game.hpp"

#include <algorithm>
#include <cstring>
#include <format>

namespace b3s {

namespace {

uint8_t content_type_from_name(const std::string& s) {
    static const char* names[] = {"Meta", "Program", "Data", "Control", "HtmlDocument", "LegalInformation", "DeltaFragment"};
    for (uint8_t i = 0; i < 7; i++)
        if (s == names[i]) return i;
    return 0xFF;
}

// <Tag>value</Tag> after `from`; empty if missing.
std::string xml_tag(const std::string& x, const std::string& tag, size_t from = 0, size_t to = std::string::npos) {
    const std::string open = "<" + tag + ">", close = "</" + tag + ">";
    size_t a = x.find(open, from);
    if (a == std::string::npos || (to != std::string::npos && a >= to)) return "";
    a += open.size();
    size_t b = x.find(close, a);
    return b == std::string::npos ? "" : x.substr(a, b - a);
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

std::string version_text(const ContentMeta& m) { return m.version ? std::format("v{}", *m.version) : "of unknown version"; }

const char* kind(uint8_t type) {
    switch (type) {
    case ContentMeta::Application: return "game";
    case ContentMeta::Patch: return "update";
    case ContentMeta::AddOn: return "DLC";
    case ContentMeta::Delta: return "update delta";
    default: return "package";
    }
}

}  // namespace

ContentMeta parse_cnmt(const Bytes& c) {
    ContentMeta m;
    m.source = "content meta";
    m.title_id = rd64(c, 0);
    m.version = rd32(c, 8);
    m.type = rd8(c, 0x0C);
    const uint16_t ext = rd16(c, 0x0E), count = rd16(c, 0x10);
    m.application_id = m.title_id;
    if ((m.type == ContentMeta::Patch || m.type == ContentMeta::AddOn || m.type == ContentMeta::Delta) && ext >= 8)
        m.application_id = rd64(c, 0x20);
    for (uint16_t i = 0; i < count; i++) {
        size_t r = 0x20 + ext + 0x38 * (size_t)i;
        if (r + 0x38 > c.size()) throw Error("content meta is truncated");
        ContentRecord rec;
        rec.id = hex(&c[r + 0x20], 16);
        rec.size = rd32(c, r + 0x30) | ((uint64_t)rd16(c, r + 0x34) << 32);
        rec.type = c[r + 0x36];
        m.contents.push_back(rec);
    }
    return m;
}

ContentMeta parse_cnmt_xml(const std::string& x) {
    ContentMeta m;
    m.source = "cnmt.xml";
    const std::string type = xml_tag(x, "Type"), id = xml_tag(x, "Id"), ver = xml_tag(x, "Version");
    if (id.empty()) throw Error("cnmt.xml has no Id");
    m.title_id = std::stoull(id, nullptr, 16);
    if (!ver.empty()) m.version = (uint32_t)std::stoul(ver);
    m.type = type == "Application" ? ContentMeta::Application : type == "Patch" ? ContentMeta::Patch
           : type == "AddOnContent" ? ContentMeta::AddOn : type == "Delta" ? ContentMeta::Delta : ContentMeta::Unknown;
    m.application_id = m.title_id;
    if (m.type == ContentMeta::Patch) m.application_id = m.title_id & ~0xFFFull;
    if (m.type == ContentMeta::AddOn) m.application_id = (m.title_id & ~0xFFFull) - 0x1000;
    for (size_t p = x.find("<Content>"); p != std::string::npos; p = x.find("<Content>", p + 1)) {
        size_t e = x.find("</Content>", p);
        ContentRecord rec;
        rec.type = content_type_from_name(xml_tag(x, "Type", p, e));
        rec.id = lower(xml_tag(x, "Id", p, e));
        std::string sz = xml_tag(x, "Size", p, e);
        rec.size = sz.empty() ? 0 : std::stoull(sz);
        m.contents.push_back(rec);
    }
    return m;
}

ContentMeta meta_from_title_id(uint64_t tid, const std::string& source) {
    ContentMeta m;
    m.source = source;
    m.title_id = tid;
    const uint64_t low = tid & 0xFFF;
    if (low == 0) m.type = ContentMeta::Application, m.application_id = tid;
    else if (low == 0x800) m.type = ContentMeta::Patch, m.application_id = tid & ~0xFFFull;
    else m.type = ContentMeta::AddOn, m.application_id = (tid & ~0xFFFull) - 0x1000;
    return m;
}

std::string describe(const ContentMeta& m) {
    if (m.type == ContentMeta::Application) return std::format("game {:016X} {}", m.title_id, version_text(m));
    if (m.type == ContentMeta::Patch || m.type == ContentMeta::AddOn || m.type == ContentMeta::Delta)
        return std::format("{} {} for game {:016X}", kind(m.type), version_text(m), m.application_id);
    return std::format("package {:016X} (type 0x{:02X}) {}", m.title_id, m.type, version_text(m));
}

std::vector<ContentMeta> identify(const File& f, const std::vector<Pfs0Entry>& entries, const Keys* keys) {
    std::vector<ContentMeta> out;
    const bool header_key = keys && keys->get("header_key") && keys->get("header_key")->size() == 32;
    // 1. The Meta NCA: authoritative, needs the keys.
    for (const auto& e : entries) {
        if (!e.name.ends_with(".cnmt.nca") || !header_key) continue;
        try {
            Nca nca(f, e.offset, e.size, *keys);
            const NcaSection* s = nca.find_section(1, 2);
            if (!s) continue;
            for (auto& [name, data] : nca.read_pfs0_files(*s))
                if (name.ends_with(".cnmt")) out.push_back(parse_cnmt(data));
        } catch (const Error&) {
            // e.g. keys for a newer key generation than prod.keys has: the header still gives the ID
            try {
                Nca h(f, e.offset, e.size, *keys, true);
                out.push_back(meta_from_title_id(h.program_id(), "NCA header"));
            } catch (const Error&) {
            }
        }
    }
    if (!out.empty()) return out;
    // 2. The plaintext cnmt.xml that many NSP tools include.
    for (const auto& e : entries)
        if (e.name.ends_with(".cnmt.xml") && e.size < (1 << 20)) {
            try {
                Bytes b = f.read(e.offset, (size_t)e.size);
                out.push_back(parse_cnmt_xml(std::string(b.begin(), b.end())));
            } catch (const std::exception&) {
            }
        }
    if (!out.empty()) return out;
    // 3. Any NCA header (needs header_key), then ticket names (<rights ID>.tik: title ID + key generation).
    if (header_key)
        for (const auto& e : entries)
            if (e.name.ends_with(".nca")) {
                try {
                    Nca h(f, e.offset, e.size, *keys, true);
                    out.push_back(meta_from_title_id(h.program_id(), "NCA header"));
                    return out;
                } catch (const Error&) {
                }
            }
    for (const auto& e : entries)
        if (e.name.size() == 36 && e.name.ends_with(".tik")) {
            Bytes id;
            if (parse_hex(e.name.substr(0, 16), id)) out.push_back(meta_from_title_id(std::stoull(e.name.substr(0, 16), nullptr, 16), "ticket"));
        }
    return out;
}

std::string mismatch_message(const std::vector<ContentMeta>& found, const std::vector<Manifest>& ms, bool have_keys) {
    std::string supported;
    for (const auto& m : ms) supported += std::format("{}{} [{}] v{}", supported.empty() ? "" : ", ", m.title(), m.title_id(), m.version());
    auto manifest_for = [&](uint64_t app) -> const Manifest* {
        for (const auto& m : ms)
            if (std::stoull(m.title_id(), nullptr, 16) == app) return &m;
        return nullptr;
    };
    for (const auto& c : found) {
        const Manifest* m = manifest_for(c.application_id);
        if (!m) continue;
        const std::string base = std::format("the base game file ({} v{})", m->title(), m->version());
        if (c.type == ContentMeta::Patch || c.type == ContentMeta::Delta)
            return std::format("this file is an update ({}) for {}, not the game itself. Select {} instead; updates are not "
                               "supported yet.",
                               version_text(c), m->title(), base);
        if (c.type == ContentMeta::AddOn)
            return std::format("this file is DLC for {}, not the game itself. Select {} instead.", m->title(), base);
        if (c.type == ContentMeta::Application) {
            std::string versions;
            for (const auto& mm : ms)
                if (mm.title_id() == m->title_id()) versions += std::format("{}v{}", versions.empty() ? "" : ", ", mm.version());
            if (c.version && std::none_of(ms.begin(), ms.end(), [&](const Manifest& mm) {
                    return mm.title_id() == m->title_id() && mm.version() == (int64_t)*c.version;
                }))
                return std::format("this file is {} {}, but this port supports only {}.", m->title(), version_text(c), versions);
            return std::format("this file is {} {}, but its program data (the Program NCA) is missing or not the "
                               "supported build.",
                               m->title(), version_text(c));
        }
    }
    if (found.empty())
        return std::format("this file is not a supported game and could not be identified{}. This port supports {}.",
                           have_keys ? "" : " (with your prod.keys available, b3setup can tell what it is)", supported);
    std::string what;
    for (const auto& c : found) what += (what.empty() ? "" : "; ") + describe(c);
    return std::format("this file is not a supported game: it contains {}. This port supports {}.", what, supported);
}

GameFile open_game_file(const fs::path& path, const std::vector<Manifest>& ms, const Keys* keys) {
    GameFile g;
    g.file = std::make_unique<File>(path);
    const File& f = *g.file;
    if (f.size() >= 0x200) {
        char magic[4];
        f.read(0x100, magic, 4);
        if (std::memcmp(magic, "HEAD", 4) == 0)
            throw Error("this file is an XCI (cartridge) dump. Convert it to an NSP first; XCI files are not supported.");
    }
    g.entries = read_pfs0(f);
    for (const auto& e : g.entries)
        if (e.name.ends_with(".ncz"))
            throw Error("this file is a compressed NSP (NSZ). Decompress it to a plain NSP first.");

    // Quick path: the official Program NCA by content ID and size.
    if ((g.manifest = match_manifest(ms, g.entries))) {
        g.program = find_entry(*g.manifest->content("Program"), g.entries);
        return g;
    }
    // Otherwise read the content meta: a supported game whose Program NCA has another name (some
    // converters rename NCAs) is still accepted; the pinned ExeFS hashes check it after decryption.
    g.metas = identify(f, g.entries, keys);
    for (const auto& c : g.metas) {
        if (c.type != ContentMeta::Application || !c.version) continue;
        for (const auto& m : ms) {
            if (std::stoull(m.title_id(), nullptr, 16) != c.title_id || m.version() != (int64_t)*c.version) continue;
            for (const auto& rec : c.contents)
                if (rec.type == 1)
                    for (const auto& e : g.entries)
                        if (nca_id(e.name) == rec.id) {
                            g.manifest = &m;
                            g.program = &e;
                            g.official_program_name = false;
                            return g;
                        }
        }
    }
    throw Error(mismatch_message(g.metas, ms, keys != nullptr));
}

}  // namespace b3s
