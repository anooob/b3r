// Unit tests for what b3setup tells the user about a game file that is not the supported build.
// Synthetic content metas only: no game data needed. Run: b3setup_test (exit code 0 = pass).
#include <cstdio>
#include <string>

#include "game.hpp"

using namespace b3s;

namespace {

int failures = 0;

void expect(bool ok, const std::string& what, const std::string& got) {
    if (ok) return;
    failures++;
    std::printf("FAIL: %s\n  got: %s\n", what.c_str(), got.c_str());
}

void expect_contains(const std::string& got, const std::string& part, const std::string& what) {
    expect(got.find(part) != std::string::npos, what + " (expected \"" + part + "\")", got);
}

Manifest manifest(const char* title, const char* tid, int version) {
    Manifest m;
    m.path = std::string(tid) + "_v" + std::to_string(version) + ".json";
    m.j = Json::parse(std::string("{\"title\": \"") + title + "\", \"title_id\": \"" + tid + "\", \"version\": " +
                      std::to_string(version) + "}");
    return m;
}

ContentMeta meta(uint64_t tid, uint8_t type, std::optional<uint32_t> version, uint64_t app) {
    ContentMeta c;
    c.title_id = tid;
    c.type = type;
    c.version = version;
    c.application_id = app;
    c.source = "content meta";
    return c;
}

}  // namespace

int main() {
    const std::vector<Manifest> ms = {manifest("Bayonetta 3", "01004A4010FEA000", 0)};
    const uint64_t game = 0x01004A4010FEA000ull;

    std::string s = mismatch_message({meta(game | 0x800, ContentMeta::Patch, 65536, game)}, ms, true);
    expect_contains(s, "is an update (v65536) for Bayonetta 3", "update");
    expect_contains(s, "Select the base game file (Bayonetta 3 v0)", "update names the base game");

    s = mismatch_message({meta(game + 0x1001, ContentMeta::AddOn, 0, game)}, ms, true);
    expect_contains(s, "is DLC for Bayonetta 3", "DLC");

    s = mismatch_message({meta(game, ContentMeta::Application, 131072, game)}, ms, true);
    expect_contains(s, "Bayonetta 3 v131072, but this port supports only v0", "other version");

    s = mismatch_message({meta(game, ContentMeta::Application, 0, game)}, ms, true);
    expect_contains(s, "Program NCA) is missing", "right version, program missing");

    s = mismatch_message({meta(0x0100000000010000ull, ContentMeta::Application, 0, 0x0100000000010000ull)}, ms, true);
    expect_contains(s, "it contains game 0100000000010000 v0", "other game");
    expect_contains(s, "This port supports Bayonetta 3 [01004A4010FEA000] v0", "other game lists the supported build");

    s = mismatch_message({}, ms, false);
    expect_contains(s, "could not be identified (with your prod.keys", "unidentified without keys");
    s = mismatch_message({}, ms, true);
    expect(s.find("prod.keys") == std::string::npos, "unidentified with keys has no keys hint", s);

    // Title IDs alone (NCA header or ticket name): update / DLC / game.
    expect(meta_from_title_id(game | 0x800, "ticket").type == ContentMeta::Patch, "title id 0x800 is an update", "");
    const ContentMeta dlc = meta_from_title_id(game + 0x1001, "ticket");
    expect(dlc.type == ContentMeta::AddOn && dlc.application_id == game, "title id +0x1001 is DLC for the game", describe(dlc));
    s = mismatch_message({meta_from_title_id(game | 0x800, "NCA header")}, ms, true);
    expect_contains(s, "update (of unknown version)", "update without a version");

    // cnmt.xml as NSP tools write it.
    const ContentMeta x = parse_cnmt_xml(
        "<ContentMeta><Type>Patch</Type><Id>0x01004a4010fea800</Id><Version>65536</Version>"
        "<Content><Type>Program</Type><Id>ABCDEF0123456789abcdef0123456789</Id><Size>123</Size></Content></ContentMeta>");
    expect(x.type == ContentMeta::Patch && x.application_id == game && x.version == 65536u, "cnmt.xml patch", describe(x));
    expect(x.contents.size() == 1 && x.contents[0].type == 1 && x.contents[0].id == "abcdef0123456789abcdef0123456789" &&
               x.contents[0].size == 123,
           "cnmt.xml content record", "");

    // Binary .cnmt: header + one Program record.
    Bytes c(0x20 + 0x10 + 0x38, 0);
    auto put = [&](size_t at, uint64_t v, int n) {
        for (int i = 0; i < n; i++) c[at + i] = (uint8_t)(v >> (8 * i));
    };
    put(0, game | 0x800, 8);
    put(8, 65536, 4);
    c[0x0C] = ContentMeta::Patch;
    put(0x0E, 0x10, 2);  // extended header size
    put(0x10, 1, 2);     // content count
    put(0x20, game, 8);  // extended header: the application
    const size_t r = 0x30;
    for (int i = 0; i < 16; i++) c[r + 0x20 + i] = (uint8_t)(0xA0 + i);
    put(r + 0x30, 0x123456789Aull, 6);
    c[r + 0x36] = 1;
    const ContentMeta b = parse_cnmt(c);
    expect(b.type == ContentMeta::Patch && b.application_id == game && b.version == 65536u, "cnmt patch", describe(b));
    expect(b.contents.size() == 1 && b.contents[0].id == "a0a1a2a3a4a5a6a7a8a9aaabacadaeaf" && b.contents[0].size == 0x123456789Aull &&
               b.contents[0].type == 1,
           "cnmt content record", b.contents.empty() ? "" : b.contents[0].id);
    c.resize(c.size() - 1);
    bool threw = false;
    try {
        parse_cnmt(c);
    } catch (const Error&) {
        threw = true;
    }
    expect(threw, "truncated cnmt throws", "");

    std::printf(failures ? "%d test(s) failed\n" : "all tests passed\n", failures);
    return failures ? 1 : 0;
}
