// Unit tests for the prod.keys checks, with made-up keys (no real key is needed or used).
#include <map>
#include <string>

#include "crypto.hpp"
#include "nca.hpp"
#include "test.hpp"

using namespace b3s;

namespace {

Bytes filled(uint8_t seed, size_t n) {
    Bytes b(n);
    for (size_t i = 0; i < n; i++) b[i] = (uint8_t)(seed * 31 + i * 7);
    return b;
}

// A consistent set of made-up keys: header_key and key_area_key_application_0a derived from
// master_key_00 / master_key_0a and the sources, the way prod.keys has them.
std::map<std::string, Bytes> consistent_keys() {
    std::map<std::string, Bytes> k;
    k["master_key_00"] = filled(1, 16);
    k["master_key_0a"] = filled(2, 16);
    k["aes_kek_generation_source"] = filled(3, 16);
    k["aes_key_generation_source"] = filled(4, 16);
    k["header_kek_source"] = filled(5, 16);
    k["header_key_source"] = filled(6, 32);
    k["key_area_key_application_source"] = filled(7, 16);
    auto kek = [&](const Bytes& src, const Bytes& master) {
        uint8_t a[16], b[16], out[16];
        Aes128(master.data()).decrypt_block(k["aes_kek_generation_source"].data(), a);
        Aes128(a).decrypt_block(src.data(), b);
        Aes128(b).decrypt_block(k["aes_key_generation_source"].data(), out);
        return Bytes(out, out + 16);
    };
    Bytes hk = k["header_key_source"];
    Aes128(kek(k["header_kek_source"], k["master_key_00"]).data()).ecb_decrypt(hk.data(), hk.size());
    k["header_key"] = hk;
    k["key_area_key_application_0a"] = kek(k["key_area_key_application_source"], k["master_key_0a"]);
    return k;
}

Keys keys_of(const std::map<std::string, Bytes>& k) {
    std::string text = "# made-up keys\n";
    for (const auto& [name, v] : k) text += name + " = " + hex(v) + "\r\n";
    return Keys::from_text(text, "test.keys");
}

std::string joined(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v) s += x + " | ";
    return s;
}

std::string load_error(const fs::path& p) {
    try {
        Keys::load(p);
    } catch (const KeyError& e) {
        return e.what();
    }
    return "(no KeyError)";
}

}  // namespace

void keys_tests() {
    const int kg = 11;  // the supported build: master_key_0a

    auto k = consistent_keys();
    Keys keys = keys_of(k);
    expect(keys.problems(kg).empty(), "consistent keys have no problems", joined(keys.problems(kg)));
    expect(keys.header_key_confirmed(), "consistent header_key is confirmed", "");

    // Only what a minimal prod.keys has: header_key and the key area key; nothing to cross-check.
    Keys minimal = keys_of({{"header_key", k["header_key"]}, {"key_area_key_application_0a", k["key_area_key_application_0a"]}});
    expect(minimal.problems(kg).empty(), "minimal keys have no problems", joined(minimal.problems(kg)));
    expect(!minimal.header_key_confirmed(), "minimal header_key is not confirmed", "");

    auto without = [&](std::initializer_list<const char*> names) {
        auto c = k;
        for (auto n : names) c.erase(n);
        return joined(keys_of(c).problems(kg));
    };
    expect_contains(without({"header_key"}), "header_key is missing", "no header_key");
    expect_contains(without({"master_key_0a", "key_area_key_application_0a"}), "master_key_0a is missing: this game needs the keys of firmware 9.1.0",
                    "no master key");
    expect(without({"key_area_key_application_0a"}).empty(), "master key alone is enough", without({"key_area_key_application_0a"}));
    expect_contains(without({"key_area_key_application_0a", "aes_kek_generation_source"}),
                    "master_key_0a is there, but aes_kek_generation_source (needed with it) is missing", "no sources");

    auto changed = [&](const char* name, size_t keep = 0) {
        auto c = k;
        if (keep) c[name].resize(keep);
        else c[name][0] ^= 1;
        return joined(keys_of(c).problems(kg));
    };
    expect_contains(changed("header_key"), "header_key does not match the one derived", "wrong header_key");
    expect_contains(changed("header_key", 16), "header_key has 32 hex digits instead of 64", "short header_key");
    expect_contains(changed("key_area_key_application_0a"), "key_area_key_application_0a does not match the one derived from master_key_0a",
                    "wrong key area key");
    expect_contains(changed("master_key_0a"), "does not match", "wrong master key");
    expect_contains(changed("master_key_0a", 8), "master_key_0a has 16 hex digits instead of 32", "short master key");

    // key_area_key(): taken from the file, or derived.
    expect(keys.key_area_key(10, 0) == k["key_area_key_application_0a"], "key area key from the file", "");
    auto c = k;
    c.erase("key_area_key_application_0a");
    expect(keys_of(c).key_area_key(10, 0) == k["key_area_key_application_0a"], "key area key derived", "");

    // Key names are case-insensitive; odd lines are skipped.
    Keys upper = Keys::from_text("HEADER_KEY = " + hex(k["header_key"], true) + "\n[section]\nnot a key\nfoo = xyz\n");
    expect(upper.get("header_key") && *upper.get("header_key") == k["header_key"], "upper-case key names", "");
    expect(!upper.get("foo"), "a value that is not hex is skipped", "");

    // Files that are not prod.keys.
    const fs::path dir = fs::temp_directory_path() / "b3setup_keys_test";
    fs::create_directories(dir);
    write_text(dir / "empty.keys", "this is not a key file\n");
    write_text(dir / "title.keys", "01004a4010fea000000000000000000a = 00112233445566778899aabbccddeeff\n");
    expect_contains(load_error(dir / "missing.keys"), "prod.keys not found at", "missing file");
    expect_contains(load_error(dir), "is not a file", "a folder");
    expect_contains(load_error(dir / "empty.keys"), "is not a prod.keys file: there are no keys in it", "no keys");
    expect_contains(load_error(dir / "title.keys"), "is a title.keys file, not prod.keys", "title.keys");
    std::error_code ec;
    fs::remove_all(dir, ec);
}
