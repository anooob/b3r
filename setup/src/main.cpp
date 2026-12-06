// b3setup: turns the user's own dump into everything the port needs, without Python or hactool.
//
//   b3setup inspect <game.nsp>                     list the contents and match a supported build
//   b3setup verify  <game.nsp>                     SHA-256 every pinned NCA against the manifest
//   b3setup extract <game.nsp> [--keys F] [--out DIR] [--romfs-image]
//                   decrypt the ExeFS (and the RomFS image) and analyse it into DIR/analysis
//   b3setup analyse <exefs-dir> [--out DIR]        re-run the ExeFS analysis on extracted files
//   b3setup code    [--analysis DIR] [modules...]  find every function (<mod>.functions.tsv)
//   b3setup layout  [game.nsp] [--analysis DIR] [--port DIR]
//                   write layout.txt and gen/modules.c; with the game file, the game reads its
//                   RomFS straight from it (else from DIR/../romfs.bin)
//   b3setup keys    [game.nsp] [--keys F]          check prod.keys (exit code 3: a key problem)
//   b3setup install <game.nsp> [--keys F] [--work DIR] [--runtime DIR] [--recomp EXE] [--opt N] [--romfs-image]
//                   all of the above, then `b3recomp gen` and `b3recomp build` into the runtime
//                   folder (default: the folder of b3setup, where b3port is). The game reads its
//                   RomFS from the game file, so it and prod.keys must stay where they are;
//                   --romfs-image writes a decrypted copy instead (about 15 GB).
// Common: --manifests DIR (default: manifests/ next to b3setup or in a parent folder).
//
// prod.keys is read where the user keeps it (default ~/.switch/prod.keys) and never copied; no key
// value is printed or written anywhere.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <format>
#include <set>

#include "analysis.hpp"
#include "crypto.hpp"
#include "game.hpp"
#include "nca.hpp"

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

using namespace b3s;

namespace {

constexpr uint64_t GiB = 1ull << 30;

struct Args {
    std::vector<std::string> pos;
    std::map<std::string, std::string> opt;
    std::set<std::string> flags;
    std::string get(const std::string& k, const std::string& def = "") const {
        auto it = opt.find(k);
        return it == opt.end() ? def : it->second;
    }
};

std::vector<std::string> utf8_args(int argc, char** argv) {
#ifdef _WIN32
    std::vector<std::string> r;
    int n = 0;
    if (LPWSTR* w = CommandLineToArgvW(GetCommandLineW(), &n)) {
        for (int i = 0; i < n; i++) {
            int len = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, nullptr, 0, nullptr, nullptr);
            std::string s(len > 0 ? len - 1 : 0, '\0');
            if (len > 1) WideCharToMultiByte(CP_UTF8, 0, w[i], -1, s.data(), len, nullptr, nullptr);
            r.push_back(std::move(s));
        }
        LocalFree(w);
        return r;
    }
#endif
    return std::vector<std::string>(argv, argv + argc);
}

fs::path self_dir(const std::string& argv0) {
#ifdef _WIN32
    wchar_t buf[32768];
    DWORD n = GetModuleFileNameW(nullptr, buf, 32768);
    if (n) return fs::path(std::wstring(buf, n)).parent_path();
#endif
    return fs::absolute(upath(argv0)).parent_path();
}

std::string quote(const std::string& a) {
    if (!a.empty() && a.find_first_of(" \t\"") == std::string::npos) return a;
    std::string q = "\"";
    size_t bs = 0;
    for (char ch : a) {
        if (ch == '\\') { bs++; continue; }
        if (ch == '"') q.append(bs * 2 + 1, '\\');
        else q.append(bs, '\\');
        bs = 0;
        q += ch;
    }
    q.append(bs * 2, '\\');
    return q + "\"";
}

// Runs a program with this console's output; returns its exit code (-1: could not start).
int run(const std::vector<std::string>& args) {
    std::fflush(stdout);
    std::fflush(stderr);
#ifdef _WIN32
    std::string cmd;
    for (const auto& a : args) cmd += (cmd.empty() ? "" : " ") + quote(a);
    std::wstring wcmd = upath(cmd).wstring(), app = upath(args[0]).wstring();
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(app.c_str(), wcmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)code;
#else
    std::vector<char*> argv;
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    pid_t pid;
    if (posix_spawn(&pid, args[0].c_str(), nullptr, nullptr, argv.data(), environ) != 0) return -1;
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
#endif
}

std::vector<Manifest> manifests(const Args& a, const fs::path& self) {
    fs::path mdir = a.opt.count("manifests") ? upath(a.get("manifests")) : find_manifest_dir(self);
    auto ms = load_manifests(mdir);
    if (ms.empty()) throw Error("no manifests found (pass --manifests DIR)");
    return ms;
}

fs::path keys_path(const Args& a) { return a.opt.count("keys") ? upath(a.get("keys")) : default_keys_path(); }

// prod.keys when it can be read (inspect and verify work without it, but say less).
std::optional<Keys> optional_keys(const Args& a, std::string* why = nullptr) {
    try {
        return Keys::load(keys_path(a));
    } catch (const Error& e) {
        if (why) *why = e.what();
        return std::nullopt;
    }
}

// Proves prod.keys on the supported build in the game file: decrypts the Program NCA's header
// and key area and checks the result against the NCA's own hashes. Throws KeyError.
void prove_keys(const Keys& keys, const GameFile& g) {
    keys.check(g.manifest->key_generation());
    Nca nca(*g.file, g.program->offset, g.program->size, keys);
}

struct Game {
    std::vector<Manifest> ms;  // GameFile points into it
    GameFile g;
};

Game open_game(const Args& a, const fs::path& self, const Keys* keys) {
    Game r;
    r.ms = manifests(a, self);
    r.g = open_game_file(upath(a.pos.at(1)), r.ms, keys);
    return r;
}

int cmd_inspect(const Args& a, const fs::path& self) {
    const auto ms = manifests(a, self);
    std::string keys_problem;
    const auto keys = optional_keys(a, &keys_problem);
    File f(upath(a.pos.at(1)));
    std::printf("%s\n", a.pos[1].c_str());
    std::vector<Pfs0Entry> entries;
    try {
        entries = read_pfs0(f);
    } catch (const Error&) {
    }
    if (!entries.empty()) {
        std::printf("  %zu entries:\n", entries.size());
        for (const auto& e : entries) std::printf("    %-44s %14llu bytes\n", e.name.c_str(), (unsigned long long)e.size);
        for (const auto& c : identify(f, entries, keys ? &*keys : nullptr))
            std::printf("  contains: %s (from the %s)\n", describe(c).c_str(), c.source.c_str());
    }
    try {
        GameFile g = open_game_file(upath(a.pos[1]), ms, keys ? &*keys : nullptr);
        std::printf("  supported build: %s [%s] v%lld (%s)%s\n", g.manifest->title().c_str(), g.manifest->title_id().c_str(),
                    (long long)g.manifest->version(), u8(g.manifest->path.filename()).c_str(),
                    g.official_program_name ? "" : "; the Program NCA has another name than the official one");
        if (!keys) {
            std::printf("  prod.keys: %s\n", keys_problem.c_str());
            return 3;
        }
        try {
            prove_keys(*keys, g);
            std::printf("  prod.keys: OK for this game (%s)\n", u8(keys->path()).c_str());
        } catch (const KeyError& e) {
            std::printf("  prod.keys: %s\n", e.what());
            return 3;
        }
    } catch (const Error& e) {
        std::printf("  NOT SUPPORTED: %s\n", e.what());
        return 1;
    }
    return 0;
}

// b3setup keys [game.nsp]: is prod.keys usable? With a game file the keys are proved on it;
// without, the file is checked on its own (present, complete, consistent).
int cmd_keys(const Args& a, const fs::path& self) {
    Keys keys = Keys::load(keys_path(a));
    if (a.pos.size() >= 2) {
        Game game = open_game(a, self, &keys);
        prove_keys(keys, game.g);
        std::printf("prod.keys (%s) works with %s v%lld.\n", u8(keys.path()).c_str(), game.g.manifest->title().c_str(),
                    (long long)game.g.manifest->version());
        return 0;
    }
    for (const auto& m : manifests(a, self)) keys.check(m.key_generation());
    std::printf("prod.keys (%s) has the keys this port needs%s. Give the game file too to prove them on it.\n",
                u8(keys.path()).c_str(), keys.header_key_confirmed() ? ", and header_key is confirmed" : "");
    return 0;
}

int cmd_verify(const Args& a, const fs::path& self) {
    const auto keys = optional_keys(a);
    Game game = open_game(a, self, keys ? &*keys : nullptr);
    const GameFile& g = game.g;
    std::printf("Verifying against %s\n", u8(g.manifest->path.filename()).c_str());
    bool ok = true;
    for (const Json& c : g.manifest->j.at("contents").arr) {
        const std::string type = c.at("type").s;
        const Pfs0Entry* e = type == "Program" ? g.program : find_entry(c, g.entries);
        if (!e) { std::printf("  %-18s MISSING\n", type.c_str()); ok = false; continue; }
        if (c.at("sha256").kind != Json::Str) { std::printf("  %-18s present (not pinned)\n", type.c_str()); continue; }
        Sha256 h;
        Progress prog(type);
        Bytes buf(8 << 20);
        for (uint64_t done = 0; done < e->size;) {
            size_t n = (size_t)std::min<uint64_t>(buf.size(), e->size - done);
            g.file->read(e->offset + done, buf.data(), n);
            h.update(buf.data(), n);
            done += n;
            if (e->size > (64ull << 20)) prog(done, e->size);
        }
        if (h.hex_digest() == c.at("sha256").s && (int64_t)e->size == c.at("size").i) std::printf("  %-18s OK\n", type.c_str());
        else {
            std::printf("  %-18s differs from official hash (normal for converted dumps; `extract` verifies the decrypted content)\n", type.c_str());
            ok = false;
        }
    }
    if (!ok) throw Error("verification failed: this dump is modified, damaged, or a different build");
    std::printf("All pinned contents match.\n");
    return 0;
}

// Decrypts the RomFS image to `out` (through a temporary file), unless a stamp shows it is there.
void write_romfs(const Nca& nca, const std::string& nca_name, const fs::path& out) {
    const NcaSection* s = nca.find_section(0, 3);
    if (!s) throw Error("the Program NCA has no RomFS");
    auto [off, size] = nca.romfs_region(*s);
    const std::string stamp = std::format("{} 0x{:X} 0x{:X}\n", nca_name, off, size);
    fs::path stamp_path = out;
    stamp_path += ".stamp";
    std::error_code ec;
    if (fs::exists(out, ec) && fs::file_size(out, ec) == size && read_text(stamp_path) == stamp) {
        std::printf("  RomFS image is up to date (%s)\n", u8(out).c_str());
        return;
    }
    fs::remove(stamp_path, ec);
    fs::path tmp = out;
    tmp += ".tmp";
    {
        std::FILE* f;
#ifdef _WIN32
        f = _wfopen(tmp.c_str(), L"wb");
#else
        f = std::fopen(tmp.c_str(), "wb");
#endif
        if (!f) throw Error("cannot write " + u8(tmp));
        Bytes buf(32 << 20);
        Progress prog("RomFS");
        for (uint64_t done = 0; done < size;) {
            size_t n = (size_t)std::min<uint64_t>(buf.size(), size - done);
            nca.read(*s, off + done, buf.data(), n);
            if (std::fwrite(buf.data(), 1, n, f) != n) {
                std::fclose(f);
                throw Error("cannot write " + u8(tmp) + " (disk full?)");
            }
            done += n;
            prog(done, size);
        }
        if (std::fclose(f) != 0) throw Error("cannot write " + u8(tmp));
    }
    fs::rename(tmp, out);
    write_text(stamp_path, stamp);
}

int cmd_extract(const Args& a, const fs::path& self, bool romfs) {
    Keys keys = Keys::load(keys_path(a));
    Game game = open_game(a, self, &keys);
    const GameFile& g = game.g;
    const Manifest* m = g.manifest;
    const Pfs0Entry* pe = g.program;
    keys.check(m->key_generation());
    if (!g.official_program_name)
        std::printf("  note: the Program NCA has another name than the official one; the ExeFS hashes decide\n");

    const fs::path out = fs::absolute(upath(a.get("out", "work")));
    fs::create_directories(out);
    const uint64_t need = (romfs ? pe->size : 0) + GiB;
    if (uint64_t free = fs::space(out).available; free < need)
        throw Error(std::format("not enough free space in {}: need ~{:.1f} GiB, have {:.1f} GiB", u8(out), need / (double)GiB, free / (double)GiB));

    std::printf("[1/3] Decrypting the ExeFS of %s v%lld\n", m->title().c_str(), (long long)m->version());
    Nca nca(*g.file, pe->offset, pe->size, keys);
    if (nca.content_type() != 0) throw Error("the Program NCA is not a program");
    auto exefs = nca.read_exefs();
    fs::create_directories(out / "exefs");
    for (auto& [name, data] : exefs) write_file(out / "exefs" / upath(name), data);

    std::printf("[2/3] Analysing the ExeFS\n");
    Json files = analyse_exefs(exefs, out / "analysis");
    std::string bad;
    for (auto& [name, rec] : files.obj)
        if (const Json* f = rec.find("segment_hash_failures"); f && !f->arr.empty()) bad += (bad.empty() ? "" : ", ") + name;
    if (!bad.empty()) throw Error("NSO segment hashes failed in: " + bad + "; the dump is damaged or modified");
    if (const Json* pins = m->j.find("exefs")) {
        std::string diff;
        for (auto& [name, pin] : pins->obj) {
            const Json* rec = files.find(name);
            if (!rec || rec->at("sha256").s != pin.at("sha256").s) diff += (diff.empty() ? "" : ", ") + name;
        }
        if (!diff.empty()) throw Error("ExeFS files differ from the pinned manifest: " + diff);
        std::printf("  ExeFS matches the pinned manifest\n");
    } else {
        std::printf("  warning: %s pins no ExeFS hashes\n", u8(m->path.filename()).c_str());
    }
    Json report = Json::object();
    report["exefs"] = files;
    report["title_id"] = m->title_id();
    report["version"] = m->version();
    write_text(out / "extract_report.json", report.dump());

    if (romfs) {
        std::printf("[3/3] Decrypting the RomFS image\n");
        write_romfs(nca, *nca_id(pe->name), out / "romfs.bin");
    }
    std::printf("Done. Output in %s\n", u8(out).c_str());
    return 0;
}

fs::path find_recomp(const Args& a, const fs::path& self) {
    if (a.opt.count("recomp")) return upath(a.get("recomp"));
#ifdef _WIN32
    const char* exe = "b3recomp.exe";
#else
    const char* exe = "b3recomp";
#endif
    std::error_code ec;
    if (fs::is_regular_file(self / exe, ec)) return self / exe;
    for (fs::path d = self; !d.empty() && d.parent_path() != d; d = d.parent_path())
        if (fs::is_regular_file(d / "recomp" / "build" / exe, ec)) return d / "recomp" / "build" / exe;
    throw Error("b3recomp not found (pass --recomp PATH)");
}

// The game reads its RomFS straight from the game file (a.pos[1]); proves the keys first.
RomfsSource romfs_from_game(const Args& a, const fs::path& self) {
    Keys keys = Keys::load(keys_path(a));
    Game game = open_game(a, self, &keys);
    prove_keys(keys, game.g);
    Nca nca(*game.g.file, game.g.program->offset, game.g.program->size, keys);
    if (!nca.find_section(0, 3)) throw Error("the Program NCA has no RomFS");
    RomfsSource r;
    r.game = fs::absolute(upath(a.pos.at(1)));
    r.keys = fs::absolute(keys.path());
    r.nca_offset = game.g.program->offset;
    r.nca_size = game.g.program->size;
    return r;
}

int cmd_install(const Args& a, const fs::path& self) {
    const auto t0 = std::chrono::steady_clock::now();
    // The launcher shows this output as it comes: no buffering when stdout is a file.
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const fs::path work = fs::absolute(upath(a.get("work", "work")));
    const fs::path runtime = a.opt.count("runtime") ? fs::absolute(upath(a.get("runtime"))) : self;
    const fs::path recomp = find_recomp(a, self);
#ifdef _WIN32
    const fs::path lib = runtime / "b3game.dll", runtime_lib = runtime / "b3port.lib";
#else
    const fs::path lib = runtime / "libb3game.so", runtime_lib = runtime / "b3port";
#endif
    std::error_code ec;
    if (!fs::exists(runtime_lib, ec)) throw Error("the runtime is missing: " + u8(runtime_lib));

    // The RomFS is read straight from the game file unless --romfs-image asks for a decrypted copy
    // (about 15 GB; then the game file and prod.keys are not needed to play).
    const bool image = a.flags.count("romfs-image") > 0;
    Args ea = a;
    ea.opt["out"] = u8(work);
    cmd_extract(ea, self, image);
    RomfsSource romfs;
    if (image) {
        romfs.image = work / "romfs.bin";
    } else {
        romfs = romfs_from_game(a, self);
        if (fs::exists(work / "romfs.bin", ec))
            std::printf("  note: %s is no longer used; delete it to free %.1f GiB\n", u8(work / "romfs.bin").c_str(),
                        fs::file_size(work / "romfs.bin", ec) / double(1ull << 30));
    }

    std::printf("Finding functions\n");
    analyse_code(work / "analysis");
    const fs::path port = work / "port";
    auto mods = write_layout(work / "analysis", port, romfs, work / "userdata");
    fs::create_directories(work / "userdata");

    std::printf("Recompiling\n");
    for (const auto& m : mods) {
        std::printf("[gen] %s at 0x%llX\n", m.name.c_str(), (unsigned long long)m.base);
        std::vector<std::string> args = {u8(recomp), "gen", u8(m.image), u8(m.functions), u8(port / "gen" / m.name),
                                         "--base", std::format("0x{:X}", m.base), "--module", m.name};
        if (m.name == "rtld") args.push_back("--all-entries");  // rtld computes entry points at run time
        if (run(args) != 0) throw Error("recompiling " + m.name + " failed");
    }
    std::printf("Building the game library\n");
    std::vector<std::string> build = {u8(recomp), "build", u8(port / "gen"), u8(lib), "--runtime-lib", u8(runtime_lib),
                                      "--opt", a.get("opt", "2"), "--obj-dir", u8(port / "game-obj")};
    // The release bundle brings its own clang and lld (toolchain/bin next to bin/, with clang's
    // headers in toolchain/lib as in an LLVM install); otherwise b3recomp finds an installed LLVM.
#ifdef _WIN32
    const fs::path bundled = recomp.parent_path().parent_path() / "toolchain" / "bin", clang = bundled / "clang.exe";
#else
    const fs::path bundled = recomp.parent_path().parent_path() / "toolchain" / "bin", clang = bundled / "clang";
#endif
    if (fs::is_regular_file(clang, ec)) build.insert(build.end(), {"--toolchain", u8(bundled)});
    if (run(build) != 0) throw Error("building the game library failed");
    std::printf("\nReady to play (%.0f s). Layout: %s\n",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), u8(port / "layout.txt").c_str());
    return 0;
}

int usage() {
    std::fprintf(stderr,
                 "usage:\n"
                 "  b3setup inspect <game.nsp>\n"
                 "  b3setup verify <game.nsp>\n"
                 "  b3setup keys [game.nsp] [--keys FILE]\n"
                 "  b3setup extract <game.nsp> [--keys FILE] [--out DIR] [--romfs-image]\n"
                 "  b3setup analyse <exefs-dir> [--out DIR]\n"
                 "  b3setup code [--analysis DIR] [modules...]\n"
                 "  b3setup layout [game.nsp] [--keys FILE] [--analysis DIR] [--port DIR]\n"
                 "  b3setup install <game.nsp> [--keys FILE] [--work DIR] [--runtime DIR] [--recomp EXE] [--opt N] [--romfs-image]\n"
                 "  common: --manifests DIR\n"
                 "exit code: 0 ok, 1 error, 2 usage, 3 a problem with prod.keys\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        const auto args = utf8_args(argc, argv);
        Args a;
        static const std::set<std::string> with_value = {"keys", "out", "analysis", "port", "work", "runtime", "recomp", "opt", "manifests"};
        for (size_t i = 1; i < args.size(); i++) {
            const std::string& s = args[i];
            if (s.rfind("--", 0) == 0 && with_value.count(s.substr(2)) && i + 1 < args.size()) a.opt[s.substr(2)] = args[++i];
            else if (s.rfind("--", 0) == 0) a.flags.insert(s.substr(2));
            else a.pos.push_back(s);
        }
        if (a.pos.empty()) return usage();
        const fs::path self = self_dir(args[0]);
        const std::string& cmd = a.pos[0];
        if (cmd == "inspect" && a.pos.size() >= 2) return cmd_inspect(a, self);
        if (cmd == "verify" && a.pos.size() >= 2) return cmd_verify(a, self);
        if (cmd == "keys") return cmd_keys(a, self);
        if (cmd == "extract" && a.pos.size() >= 2) return cmd_extract(a, self, a.flags.count("romfs-image") > 0);
        if (cmd == "analyse" && a.pos.size() >= 2) {
            std::map<std::string, Bytes> files;
            for (const auto& de : fs::directory_iterator(upath(a.pos[1])))
                if (de.is_regular_file()) files[u8(de.path().filename())] = read_file(de.path());
            analyse_exefs(files, upath(a.get("out", "work/analysis")));
            return 0;
        }
        if (cmd == "code") {
            std::vector<std::string> mods(a.pos.begin() + 1, a.pos.end());
            analyse_code(upath(a.get("analysis", "work/analysis")), mods);
            return 0;
        }
        if (cmd == "layout") {
            const fs::path an = fs::absolute(upath(a.get("analysis", "work/analysis")));
            RomfsSource romfs;
            if (a.pos.size() >= 2) romfs = romfs_from_game(a, self);
            else romfs.image = an.parent_path() / "romfs.bin";
            write_layout(an, upath(a.get("port", "work/port")), romfs, an.parent_path() / "userdata");
            return 0;
        }
        if (cmd == "install" && a.pos.size() >= 2) return cmd_install(a, self);
        return usage();
    } catch (const KeyError& e) {
        std::fflush(stdout);
        std::fprintf(stderr, "error: %s\n", e.what());
        return 3;
    } catch (const std::exception& e) {
        std::fflush(stdout);
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
