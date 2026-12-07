// fsp-srv - filesystem.
//
//   RomFS      read-only IStorage over the RomFS image, straight from the user's game file
//              (decrypted as read) or from a decrypted romfs.bin
//   save data  IFileSystem over host folders in <data>/save/...
//   SD card    IFileSystem over <data>/sdcard
#include <algorithm>
#include <cstring>
#include <memory>
#include <cstdio>
#include <filesystem>
#include <mutex>
#ifdef _WIN32
#include <io.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "../ipc.hpp"
#include "../memory.hpp"
#include "../runtime.hpp"
#include "nca.hpp"  // b3setup: NCA decryption

namespace fs = std::filesystem;

namespace rt {
namespace {

// fs result codes (module 2)
constexpr uint32_t R_PATH_NOT_FOUND = 0x202, R_PATH_ALREADY_EXISTS = 0x402, R_OUT_OF_RANGE = 0x2EE02,
                   R_TARGET_NOT_FOUND = 0x7D402;

int fseek64(FILE* f, int64_t off) {
#ifdef _WIN32
    return _fseeki64(f, off, SEEK_SET);
#else
    return fseeko(f, off, SEEK_SET);
#endif
}

// Reads into guest memory through a bounce buffer. The OS fails a read into write-protected
// (GPU-cached) pages instead of raising the fault that releases them; memcpy does raise it.
size_t read_guest(FILE* f, uint64_t addr, size_t size) {
    static thread_local std::vector<uint8_t> tmp(1 << 20);
    size_t done = 0;
    while (done < size) {
        size_t n = std::fread(tmp.data(), 1, std::min(size - done, tmp.size()), f);
        if (!n) break;
        std::memcpy(memory().ptr(addr + done), tmp.data(), n);
        done += n;
    }
    return done;
}

// Converts a guest path ("/dir/file") to a host path under root, dropping ".." components.
fs::path host_path(const fs::path& root, const std::string& guest) {
    fs::path p = root;
    std::string part;
    for (size_t i = 0; i <= guest.size(); i++) {
        if (i == guest.size() || guest[i] == '/') {
            if (!part.empty() && part != "." && part != "..") p /= fs::u8path(part);
            part.clear();
        } else part += guest[i];
    }
    return p;
}

std::string pop_path(IpcCtx& c, size_t i) {
    auto b = c.read_in(i);
    return std::string((const char*)b.data(), strnlen((const char*)b.data(), b.size()));
}

// ---------------------------------------------------------------- RomFS storage
// The raw RomFS image (the game's SDK parses the structure itself), read either straight from the
// user's game file, decrypting the Program NCA's RomFS section with AES-CTR as it reads (the key
// is derived from prod.keys at start-up, never stored), or from a decrypted romfs.bin.
class RomStorage : public ServiceObject {
public:
    RomStorage() : ServiceObject("fsp:IStorage(RomFS)") {
        if (!config().romfs_game.empty()) open_game();
        else open_image();
        on(0, "Read", [this](IpcCtx& c) {
            int64_t off = c.pop<int64_t>(), size = c.pop<int64_t>();
            Buf b = c.out_buf(0);
            if (off < 0 || size < 0 || off + size > size_ || (uint64_t)size > b.size) { c.result = R_OUT_OF_RANGE; return; }
            // Reading and decrypting takes milliseconds: without the kernel lock, so other guest
            // threads (the game's main thread, audio) keep running meanwhile. The caller is blocked
            // in this request, so its buffer stays mapped; RomStorage has a lock of its own.
            bool ok = false;
            kernel().unlocked([&] {
                std::lock_guard g(m_);
                ok = read(off, b.addr, (size_t)size);
            });
            if (!ok) c.result = R_OUT_OF_RANGE;
        });
        on(4, "GetSize", [this](IpcCtx& c) { c.push<int64_t>(size_); });
        stub(2, "Flush");
    }
    ~RomStorage() override {
        if (f_) std::fclose(f_);
    }

private:
    void open_image() {
        f_ = std::fopen(config().romfs.c_str(), "rb");
        if (!f_) fatal(current_cpu(), "cannot open RomFS image %s (run: b3setup extract <game.nsp> --romfs-image)", config().romfs.c_str());
        size_ = (int64_t)fs::file_size(config().romfs);
        log("[fs] RomFS image %s (%lld MiB)", config().romfs.c_str(), (long long)(size_ >> 20));
    }

    void open_game() {
        const Config& cf = config();
        std::error_code ec;
        if (!fs::is_regular_file(b3s::upath(cf.romfs_game), ec))
            fatal(current_cpu(), "the game file %s is missing (moved or deleted?). Put it back, or run setup again with its new place.",
                  cf.romfs_game.c_str());
        try {
            game_ = std::make_unique<b3s::File>(b3s::upath(cf.romfs_game));
            const b3s::Keys keys = b3s::Keys::load(b3s::upath(cf.keys));
            nca_ = std::make_unique<b3s::Nca>(*game_, cf.romfs_nca_offset, cf.romfs_nca_size, keys);
            sec_ = nca_->find_section(0, 3);
            if (!sec_) throw b3s::Error("the Program NCA has no RomFS");
            auto [off, size] = nca_->romfs_region(*sec_);
            data_off_ = off;
            size_ = (int64_t)size;
        } catch (const b3s::KeyError& e) {
            fatal(current_cpu(), "cannot decrypt the game's data: %s", e.what());
        } catch (const std::exception& e) {
            fatal(current_cpu(), "cannot read the game's data from %s: %s (was the game file replaced? run setup again)",
                  cf.romfs_game.c_str(), e.what());
        }
        log("[fs] RomFS from %s (%lld MiB, decrypted as read)", cf.romfs_game.c_str(), (long long)(size_ >> 20));
    }

    // Copies through a bounce buffer: the OS fails a read into write-protected (GPU-cached) guest
    // pages instead of raising the fault that releases them; memcpy does raise it.
    bool read(int64_t off, uint64_t addr, size_t size) {
        if (!nca_) {
            fseek64(f_, off);
            return read_guest(f_, addr, size) == size;
        }
        static thread_local std::vector<uint8_t> tmp(1 << 20);
        try {
            for (size_t done = 0; done < size;) {
                const size_t n = std::min(size - done, tmp.size());
                nca_->read(*sec_, data_off_ + (uint64_t)off + done, tmp.data(), n);
                std::memcpy(memory().ptr(addr + done), tmp.data(), n);
                done += n;
            }
        } catch (const std::exception& e) {
            log("[fs] RomFS read at 0x%llx failed: %s", (unsigned long long)off, e.what());
            return false;
        }
        return true;
    }

    FILE* f_ = nullptr;                    // romfs.bin
    std::unique_ptr<b3s::File> game_;      // or the game file
    std::unique_ptr<b3s::Nca> nca_;
    const b3s::NcaSection* sec_ = nullptr;
    uint64_t data_off_ = 0;                // RomFS data level in the section
    int64_t size_ = 0;
    std::mutex m_;
};

// ---------------------------------------------------------------- host-backed filesystem
class HostFile : public ServiceObject {
public:
    HostFile(FILE* f, uint32_t mode) : ServiceObject("fsp:IFile"), f_(f) {
        (void)mode;
        on(0, "Read", [this](IpcCtx& c) {
            c.pop<uint32_t>();
            int64_t off = c.pop<int64_t>(), size = c.pop<int64_t>();
            Buf b = c.out_buf(0);
            fseek64(f_, off);
            size_t n = read_guest(f_, b.addr, (size_t)std::min<uint64_t>(size, b.size));
            c.push<int64_t>((int64_t)n);
        });
        on(1, "Write", [this](IpcCtx& c) {
            c.pop<uint32_t>();
            int64_t off = c.pop<int64_t>(), size = c.pop<int64_t>();
            Buf b = c.in_buf(0);
            fseek64(f_, off);
            std::fwrite(memory().ptr(b.addr), 1, (size_t)std::min<uint64_t>(size, b.size), f_);
        });
        on(2, "Flush", [this](IpcCtx&) { std::fflush(f_); });
        on(3, "SetSize", [this](IpcCtx& c) {
            int64_t size = c.pop<int64_t>();
            std::fflush(f_);
#ifdef _WIN32
            _chsize_s(_fileno(f_), size);
#else
            ftruncate(fileno(f_), size);
#endif
        });
        on(4, "GetSize", [this](IpcCtx& c) {
            std::fflush(f_);
#ifdef _WIN32
            c.push<int64_t>(_filelengthi64(_fileno(f_)));
#else
            struct stat st;
            fstat(fileno(f_), &st);
            c.push<int64_t>(st.st_size);
#endif
        });
    }
    ~HostFile() override { std::fclose(f_); }

private:
    FILE* f_;
};

class HostDirectory : public ServiceObject {
public:
    HostDirectory(const fs::path& p, uint32_t filter) : ServiceObject("fsp:IDirectory") {
        std::error_code ec;
        for (auto& e : fs::directory_iterator(p, ec)) {
            bool dir = e.is_directory();
            if ((dir && !(filter & 1)) || (!dir && !(filter & 2))) continue;
            auto u8 = e.path().filename().u8string();
            entries_.push_back(Entry{std::string((const char*)u8.data(), u8.size()), dir, dir ? 0 : (int64_t)e.file_size()});
        }
        on(0, "Read", [this](IpcCtx& c) {
            Buf b = c.out_buf(0);
            size_t max = b.size / 0x310, n = 0;
            for (; n < max && pos_ < entries_.size(); n++, pos_++) {
                uint8_t ent[0x310] = {};
                auto& e = entries_[pos_];
                std::memcpy(ent, e.name.data(), std::min<size_t>(e.name.size(), 0x300));
                ent[0x304] = e.dir ? 0 : 1;
                std::memcpy(ent + 0x308, &e.size, 8);
                std::memcpy(memory().ptr(b.addr + n * 0x310), ent, sizeof ent);
            }
            c.push<int64_t>((int64_t)n);
        });
        on(1, "GetEntryCount", [this](IpcCtx& c) { c.push<int64_t>((int64_t)entries_.size()); });
    }

private:
    struct Entry {
        std::string name;
        bool dir;
        int64_t size;
    };
    std::vector<Entry> entries_;
    size_t pos_ = 0;
};

class HostFileSystem : public ServiceObject {
public:
    HostFileSystem(std::string what, fs::path root) : ServiceObject("fsp:IFileSystem(" + what + ")"), root_(std::move(root)) {
        std::error_code ec;
        fs::create_directories(root_, ec);
        on(0, "CreateFile", [this](IpcCtx& c) {
            c.pop<uint32_t>();
            int64_t size = c.pop<int64_t>();
            fs::path p = path(c, 0);
            if (fs::exists(p)) { c.result = R_PATH_ALREADY_EXISTS; return; }
            FILE* f = std::fopen(p.string().c_str(), "wb");
            if (!f) { c.result = R_PATH_NOT_FOUND; return; }
            if (size > 0) { fseek64(f, size - 1); std::fputc(0, f); }
            std::fclose(f);
        });
        on(1, "DeleteFile", [this](IpcCtx& c) {
            std::error_code e;
            if (!fs::remove(path(c, 0), e)) c.result = R_PATH_NOT_FOUND;
        });
        on(2, "CreateDirectory", [this](IpcCtx& c) {
            fs::path p = path(c, 0);
            if (fs::exists(p)) { c.result = R_PATH_ALREADY_EXISTS; return; }
            std::error_code e;
            fs::create_directories(p, e);
        });
        on(3, "DeleteDirectory", [this](IpcCtx& c) {
            std::error_code e;
            if (!fs::remove(path(c, 0), e)) c.result = R_PATH_NOT_FOUND;
        });
        on(4, "DeleteDirectoryRecursively", [this](IpcCtx& c) {
            std::error_code e;
            fs::remove_all(path(c, 0), e);
        });
        auto rename = [this](IpcCtx& c) {
            std::error_code e;
            fs::rename(path(c, 0), path(c, 1), e);
            if (e) c.result = R_PATH_NOT_FOUND;
        };
        on(5, "RenameFile", rename);
        on(6, "RenameDirectory", rename);
        on(7, "GetEntryType", [this](IpcCtx& c) {
            fs::path p = path(c, 0);
            if (!fs::exists(p)) { c.result = R_PATH_NOT_FOUND; return; }
            c.push<uint32_t>(fs::is_directory(p) ? 0 : 1);
        });
        on(8, "OpenFile", [this](IpcCtx& c) {
            uint32_t mode = c.pop<uint32_t>();
            fs::path p = path(c, 0);
            if (!fs::is_regular_file(p)) { c.result = R_PATH_NOT_FOUND; return; }
            FILE* f = std::fopen(p.string().c_str(), (mode & 2) ? "r+b" : "rb");
            if (!f) { c.result = R_PATH_NOT_FOUND; return; }
            c.push_object(std::make_shared<HostFile>(f, mode));
        });
        on(9, "OpenDirectory", [this](IpcCtx& c) {
            uint32_t filter = c.pop<uint32_t>();
            fs::path p = path(c, 0);
            if (!fs::is_directory(p)) { c.result = R_PATH_NOT_FOUND; return; }
            c.push_object(std::make_shared<HostDirectory>(p, filter));
        });
        stub(10, "Commit");
        on(11, "GetFreeSpaceSize", [](IpcCtx& c) { c.push<int64_t>(0x40000000); });
        on(12, "GetTotalSpaceSize", [](IpcCtx& c) { c.push<int64_t>(0x40000000); });
        on(13, "CleanDirectoryRecursively", [this](IpcCtx& c) {
            std::error_code e;
            for (auto& d : fs::directory_iterator(path(c, 0), e)) fs::remove_all(d.path(), e);
        });
        on(14, "GetFileTimeStampRaw", [](IpcCtx& c) {
            for (int i = 0; i < 4; i++) c.push<uint64_t>(0);
        });
    }

private:
    fs::path path(IpcCtx& c, size_t i) {
        std::string g = pop_path(c, i);
        if (g_trace) log("[fs] %s: %s", name().c_str(), g.c_str());
        return host_path(root_, g);
    }
    fs::path root_;
};

class SaveDataInfoReader : public ServiceObject {
public:
    SaveDataInfoReader() : ServiceObject("fsp:ISaveDataInfoReader") {
        on(0, "Read", [](IpcCtx& c) { c.push<int64_t>(0); });
    }
};

std::shared_ptr<ServiceObject> open_save(IpcCtx& c) {
    uint8_t space = c.pop<uint8_t>();
    struct Attr {
        uint64_t program_id, uid_lo, uid_hi, system_id;
        uint8_t type, rank;
        uint16_t index;
        uint32_t pad;
        uint64_t extra[3];
    } a = c.pop<Attr>();
    char dir[96];
    std::snprintf(dir, sizeof dir, "type%u_%016llx%016llx_%016llx", a.type, (unsigned long long)a.uid_hi,
                  (unsigned long long)a.uid_lo, (unsigned long long)a.system_id);
    log("[fs] open save data (space %u) -> save/%s", space, dir);
    return std::make_shared<HostFileSystem>("save", fs::u8path(config().data_dir) / "save" / dir);
}

class FileSystemProxy : public ServiceObject {
public:
    FileSystemProxy() : ServiceObject("fsp-srv") {
        stub(1, "SetCurrentProcess");
        on(18, "OpenSdCardFileSystem", [](IpcCtx& c) {
            c.push_object(std::make_shared<HostFileSystem>("sdcard", fs::u8path(config().data_dir) / "sdcard"));
        });
        stub(22, "CreateSaveDataFileSystem");
        stub(23, "CreateSaveDataFileSystemBySystemSaveDataId");
        on(51, "OpenSaveDataFileSystem", [](IpcCtx& c) { c.push_object(open_save(c)); });
        on(52, "OpenSaveDataFileSystemBySystemSaveDataId", [](IpcCtx& c) { c.push_object(open_save(c)); });
        on(53, "OpenReadOnlySaveDataFileSystem", [](IpcCtx& c) { c.push_object(open_save(c)); });
        on(60, "OpenSaveDataInfoReader", [](IpcCtx& c) { c.push_object(std::make_shared<SaveDataInfoReader>()); });
        on(61, "OpenSaveDataInfoReaderBySaveDataSpaceId", [](IpcCtx& c) { c.push_object(std::make_shared<SaveDataInfoReader>()); });
        on(200, "OpenDataStorageByCurrentProcess", [](IpcCtx& c) { c.push_object(std::make_shared<RomStorage>()); });
        on(202, "OpenDataStorageByDataId", [](IpcCtx& c) {
            uint8_t storage = c.pop<uint8_t>();
            uint64_t id = c.pop<uint64_t>();
            log("[fs] OpenDataStorageByDataId(storage %u, data 0x%016llx): system data not available", storage, (unsigned long long)id);
            c.result = R_TARGET_NOT_FOUND;
        });
        on(203, "OpenPatchDataStorageByCurrentProcess", [](IpcCtx& c) { c.result = R_TARGET_NOT_FOUND; });
        stub(1003, "DisableAutoSaveDataCreation");
        stub(1004, "SetGlobalAccessLogMode");
        on(1005, "GetGlobalAccessLogMode", [](IpcCtx& c) { c.push<uint32_t>(0); });
        stub(1006, "OutputAccessLogToSdCard");
        on(1011, "GetProgramIndexForAccessLog", [](IpcCtx& c) {
            c.push<uint32_t>(0);
            c.push<uint32_t>(1);
        });
        stub(1016, "FlushAccessLogOnSdCard");
    }
    uint16_t pointer_buffer_size() const override { return 0x800; }
};

const bool registered = (register_service("fsp-srv", [] { return std::make_shared<FileSystemProxy>(); }), true);

}  // namespace
}  // namespace rt
