// NSO, NPDM and the ExeFS report (port of tools/b3tool/nso.py, lz4.py, npdm.py, cli.py).
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <format>
#include <set>

#include "analysis.hpp"
#include "crypto.hpp"

namespace b3s {

Bytes lz4_decompress_block(const uint8_t* src, size_t n, size_t out_size) {
    Bytes dst;
    dst.reserve(out_size);
    size_t i = 0;
    auto byte = [&]() -> uint8_t {
        if (i >= n) throw Error("LZ4: truncated input");
        return src[i++];
    };
    while (i < n) {
        uint8_t token = byte();
        size_t lit = token >> 4;
        if (lit == 15)
            for (uint8_t b = 255; b == 255;) lit += (b = byte());
        if (lit) {
            if (n - i < lit) throw Error("LZ4: truncated input");
            dst.insert(dst.end(), src + i, src + i + lit);
            i += lit;
        }
        if (i >= n) break;  // the last sequence carries literals only
        size_t off = byte();
        off |= (size_t)byte() << 8;
        if (!off) throw Error("LZ4: zero match offset");
        size_t ml = token & 15;
        if (ml == 15)
            for (uint8_t b = 255; b == 255;) ml += (b = byte());
        ml += 4;
        if (off > dst.size()) throw Error("LZ4: match offset before start of output");
        size_t start = dst.size() - off;
        for (size_t k = 0; k < ml; k++) dst.push_back(dst[start + k]);  // overlapping copies repeat
    }
    if (dst.size() != out_size) throw Error(std::format("LZ4: expected {} bytes, got {}", out_size, dst.size()));
    return dst;
}

namespace {

const char* dt_name(int64_t tag) {
    switch (tag) {
    case 0: return "NULL"; case 1: return "NEEDED"; case 2: return "PLTRELSZ"; case 3: return "PLTGOT";
    case 4: return "HASH"; case 5: return "STRTAB"; case 6: return "SYMTAB"; case 7: return "RELA";
    case 8: return "RELASZ"; case 9: return "RELAENT"; case 10: return "STRSZ"; case 11: return "SYMENT";
    case 12: return "INIT"; case 13: return "FINI"; case 14: return "SONAME"; case 20: return "PLTREL";
    case 23: return "JMPREL"; case 24: return "BIND_NOW"; case 25: return "INIT_ARRAY"; case 26: return "FINI_ARRAY";
    case 27: return "INIT_ARRAYSZ"; case 28: return "FINI_ARRAYSZ"; case 30: return "FLAGS";
    case 0x6FFFFEF5: return "GNU_HASH"; case 0x6FFFFFF9: return "RELACOUNT"; case 0x6FFFFFFB: return "FLAGS_1";
    default: return nullptr;
    }
}
std::string sym_type(unsigned t) {
    switch (t) {
    case 0: return "NOTYPE"; case 1: return "OBJECT"; case 2: return "FUNC"; case 3: return "SECTION";
    case 4: return "FILE"; case 6: return "TLS"; default: return std::to_string(t);
    }
}
std::string sym_bind(unsigned b) {
    switch (b) {
    case 0: return "LOCAL"; case 1: return "GLOBAL"; case 2: return "WEAK"; default: return std::to_string(b);
    }
}
std::string cstr(const uint8_t* p, size_t n) {
    size_t e = 0;
    while (e < n && p[e]) e++;
    return std::string((const char*)p, e);
}

Json parse_mod0(const Bytes& image) {
    Json out = Json::object();
    uint32_t mod0_off = rd32(image, 4);
    if ((uint64_t)mod0_off + 0x1C > image.size() || std::memcmp(&image[mod0_off], "MOD0", 4) != 0) {
        out["mod0"] = nullptr;
        return out;
    }
    static const char* keys[6] = {"dynamic", "bss_start", "bss_end", "eh_frame_hdr_start", "eh_frame_hdr_end", "module_object"};
    Json mod0 = Json::object();
    mod0["offset"] = (int64_t)mod0_off;
    int64_t vals[6];
    for (int k = 0; k < 6; k++) {
        vals[k] = (int64_t)mod0_off + (int32_t)rd32(image, mod0_off + 4 + 4 * k);
        mod0[keys[k]] = vals[k];
    }
    out["mod0"] = mod0;

    std::vector<std::pair<std::string, std::vector<uint64_t>>> dyn;
    for (int64_t pos = vals[0]; pos >= 0 && (uint64_t)pos + 16 <= image.size(); pos += 16) {
        int64_t tag = (int64_t)rd64(image, (size_t)pos);
        uint64_t val = rd64(image, (size_t)pos + 8);
        if (tag == 0) break;
        const char* nm = dt_name(tag);
        std::string name = nm ? nm : tag < 0 ? std::format("-0x{:X}", (uint64_t)-tag) : std::format("0x{:X}", tag);
        auto it = std::find_if(dyn.begin(), dyn.end(), [&](auto& e) { return e.first == name; });
        if (it == dyn.end()) dyn.push_back({name, {val}});
        else it->second.push_back(val);
    }
    auto first = [&](const char* name) -> uint64_t {
        for (auto& [k, v] : dyn)
            if (k == name) return v[0];
        return 0;
    };
    Json dj = Json::object();
    for (auto& [k, vs] : dyn) {
        Json a = Json::array();
        for (uint64_t v : vs) a.push(std::format("0x{:X}", v));
        dj[k] = a;
    }
    out["dynamic"] = dj;
    Json rel = Json::object();
    rel["rela_count"] = first("RELASZ") / 24;
    rel["relative_count"] = first("RELACOUNT");
    rel["plt_count"] = first("PLTRELSZ") / 24;
    out["relocations"] = rel;
    return out;
}

}  // namespace

Json dump_nso(const std::string& name, const Bytes& data, const fs::path& out_dir) {
    if (data.size() < 0x100 || std::memcmp(data.data(), "NSO0", 4) != 0) throw Error(name + ": not an NSO file");
    const uint32_t version = rd32(data, 4), flags = rd32(data, 12);
    struct Seg {
        std::string name;
        uint32_t mem, size;
        Bytes content;
    };
    std::vector<Seg> segs;
    Json segj = Json::array();
    static const char* names[3] = {"text", "rodata", "data"};
    for (int idx = 0; idx < 3; idx++) {
        uint32_t file_off = rd32(data, 0x10 + 0x10 * idx), mem = rd32(data, 0x14 + 0x10 * idx), size = rd32(data, 0x18 + 0x10 * idx);
        uint32_t csize = rd32(data, 0x60 + 4 * idx);
        bool compressed = flags & (1u << idx), check = flags & (8u << idx);
        uint32_t stored = compressed ? csize : size;
        if ((uint64_t)file_off + stored > data.size()) throw Error(std::format("{}: segment extends past end of file", names[idx]));
        Bytes content = compressed ? lz4_decompress_block(&data[file_off], stored, size)
                                   : Bytes(data.begin() + file_off, data.begin() + file_off + stored);
        uint8_t d[32];
        Sha256 sh;
        sh.update(content.data(), content.size());
        sh.final(d);
        Json s = Json::object();
        s["name"] = names[idx];
        s["mem_offset"] = mem;
        s["size"] = size;
        s["compressed"] = compressed;
        s["hash_checked"] = check;
        s["hash_ok"] = check ? Json(std::memcmp(d, &data[0xA0 + 0x20 * idx], 32) == 0) : Json();
        s["sha256"] = hex(d, 32);
        segj.push(s);
        segs.push_back({names[idx], mem, size, std::move(content)});
    }
    const uint32_t bss_size = rd32(data, 0x3C);
    const uint64_t bss_start = (uint64_t)segs[2].mem + segs[2].size;
    const uint64_t image_size = (bss_start + bss_size + 0xFFF) & ~0xFFFull;
    Bytes image(image_size, 0);
    for (const auto& s : segs) {
        if ((uint64_t)s.mem + s.size > image_size) throw Error(s.name + ": segment overlaps or exceeds image");
        std::memcpy(&image[s.mem], s.content.data(), s.content.size());
    }

    Json info = Json::object();
    info["format_version"] = version;
    info["flags"] = flags;
    info["build_id"] = hex(&data[0x40], 0x20, true);
    info["image_size"] = image_size;
    info["segments"] = segj;
    Json bss = Json::object();
    bss["mem_offset"] = bss_start;
    bss["size"] = bss_size;
    info["bss"] = bss;
    Json rr = Json::object();
    const char* rnames[3] = {"api_info", "dynstr", "dynsym"};
    uint32_t roff[3], rsize[3];
    for (int k = 0; k < 3; k++) {
        roff[k] = rd32(data, 0x88 + 8 * k);
        rsize[k] = rd32(data, 0x8C + 8 * k);
        Json e = Json::object();
        e["offset"] = roff[k];
        e["size"] = rsize[k];
        rr[rnames[k]] = e;
    }
    info["rodata_relative"] = rr;
    for (auto& [k, v] : parse_mod0(image).obj) info[k] = v;
    info["file_sha256"] = Sha256::hex_of(data.data(), data.size());

    // Dynamic symbols
    struct Sym {
        std::string name;
        uint64_t value, size;
        std::string type, bind;
        bool defined;
    };
    std::vector<Sym> syms;
    {
        const uint64_t ro = segs[1].mem, sym_off = ro + roff[2], str_off = ro + roff[1];
        if (str_off + rsize[1] > image.size() || sym_off + rsize[2] > image.size()) throw Error(name + ": symbol table outside the image");
        for (uint32_t i = 0; i < rsize[2] / 24; i++) {
            const uint8_t* e = &image[sym_off + 24 * i];
            uint32_t name_off = rd32(e);
            uint16_t shndx = (uint16_t)(e[6] | e[7] << 8);
            std::string nm = name_off < rsize[1] ? cstr(&image[str_off + name_off], rsize[1] - name_off) : "";
            if (nm.empty()) continue;
            syms.push_back({nm, rd64(e + 8), rd64(e + 16), sym_type(e[4] & 0xF), sym_bind(e[4] >> 4), shndx != 0});
        }
    }
    Json sj = Json::object();
    sj["exported"] = (int64_t)std::count_if(syms.begin(), syms.end(), [](auto& s) { return s.defined; });
    sj["imported"] = (int64_t)std::count_if(syms.begin(), syms.end(), [](auto& s) { return !s.defined; });
    info["symbols"] = sj;

    fs::create_directories(out_dir);
    write_file(out_dir / (name + ".image.bin"), image);
    write_text(out_dir / (name + ".json"), info.dump());
    std::stable_sort(syms.begin(), syms.end(), [](const Sym& a, const Sym& b) {
        if (a.defined != b.defined) return a.defined;
        if (a.value != b.value) return a.value < b.value;
        return a.name < b.name;
    });
    std::string tsv = "value\tsize\ttype\tbind\tdefined\tname\n";
    for (const auto& s : syms) tsv += std::format("0x{:X}\t{}\t{}\t{}\t{}\t{}\n", s.value, s.size, s.type, s.bind, (int)s.defined, s.name);
    write_text(out_dir / (name + ".symbols.tsv"), tsv);
    return info;
}

// ---------------------------------------------------------------- NPDM
namespace {
const char* svc_name(unsigned id) {
    static const std::pair<unsigned, const char*> t[] = {
        {0x01, "SetHeapSize"}, {0x02, "SetMemoryPermission"}, {0x03, "SetMemoryAttribute"}, {0x04, "MapMemory"},
        {0x05, "UnmapMemory"}, {0x06, "QueryMemory"}, {0x07, "ExitProcess"}, {0x08, "CreateThread"},
        {0x09, "StartThread"}, {0x0A, "ExitThread"}, {0x0B, "SleepThread"}, {0x0C, "GetThreadPriority"},
        {0x0D, "SetThreadPriority"}, {0x0E, "GetThreadCoreMask"}, {0x0F, "SetThreadCoreMask"},
        {0x10, "GetCurrentProcessorNumber"}, {0x11, "SignalEvent"}, {0x12, "ClearEvent"}, {0x13, "MapSharedMemory"},
        {0x14, "UnmapSharedMemory"}, {0x15, "CreateTransferMemory"}, {0x16, "CloseHandle"}, {0x17, "ResetSignal"},
        {0x18, "WaitSynchronization"}, {0x19, "CancelSynchronization"}, {0x1A, "ArbitrateLock"},
        {0x1B, "ArbitrateUnlock"}, {0x1C, "WaitProcessWideKeyAtomic"}, {0x1D, "SignalProcessWideKey"},
        {0x1E, "GetSystemTick"}, {0x1F, "ConnectToNamedPort"}, {0x20, "SendSyncRequestLight"},
        {0x21, "SendSyncRequest"}, {0x22, "SendSyncRequestWithUserBuffer"}, {0x23, "SendAsyncRequestWithUserBuffer"},
        {0x24, "GetProcessId"}, {0x25, "GetThreadId"}, {0x26, "Break"}, {0x27, "OutputDebugString"},
        {0x28, "ReturnFromException"}, {0x29, "GetInfo"}, {0x2A, "FlushEntireDataCache"}, {0x2B, "FlushDataCache"},
        {0x2C, "MapPhysicalMemory"}, {0x2D, "UnmapPhysicalMemory"}, {0x2E, "GetDebugFutureThreadInfo"},
        {0x2F, "GetLastThreadInfo"}, {0x30, "GetResourceLimitLimitValue"}, {0x31, "GetResourceLimitCurrentValue"},
        {0x32, "SetThreadActivity"}, {0x33, "GetThreadContext3"}, {0x34, "WaitForAddress"}, {0x35, "SignalToAddress"},
        {0x36, "SynchronizePreemptionState"}, {0x37, "GetResourceLimitPeakValue"}, {0x3C, "KernelDebug"},
        {0x3D, "ChangeKernelTraceState"}, {0x40, "CreateSession"}, {0x41, "AcceptSession"},
        {0x42, "ReplyAndReceiveLight"}, {0x43, "ReplyAndReceive"}, {0x44, "ReplyAndReceiveWithUserBuffer"},
        {0x45, "CreateEvent"}, {0x48, "MapPhysicalMemoryUnsafe"}, {0x49, "UnmapPhysicalMemoryUnsafe"},
        {0x4A, "SetUnsafeLimit"}, {0x4B, "CreateCodeMemory"}, {0x4C, "ControlCodeMemory"}, {0x4D, "SleepSystem"},
        {0x4E, "ReadWriteRegister"}, {0x4F, "SetProcessActivity"}, {0x50, "CreateSharedMemory"},
        {0x51, "MapTransferMemory"}, {0x52, "UnmapTransferMemory"}, {0x53, "CreateInterruptEvent"},
        {0x54, "QueryPhysicalAddress"}, {0x55, "QueryIoMapping"}, {0x56, "CreateDeviceAddressSpace"},
        {0x57, "AttachDeviceAddressSpace"}, {0x58, "DetachDeviceAddressSpace"}, {0x59, "MapDeviceAddressSpaceByForce"},
        {0x5A, "MapDeviceAddressSpaceAligned"}, {0x5C, "UnmapDeviceAddressSpace"}, {0x5D, "InvalidateProcessDataCache"},
        {0x5E, "StoreProcessDataCache"}, {0x5F, "FlushProcessDataCache"}, {0x60, "DebugActiveProcess"},
        {0x61, "BreakDebugProcess"}, {0x62, "TerminateDebugProcess"}, {0x63, "GetDebugEvent"},
        {0x64, "ContinueDebugEvent"}, {0x65, "GetProcessList"}, {0x66, "GetThreadList"},
        {0x67, "GetDebugThreadContext"}, {0x68, "SetDebugThreadContext"}, {0x69, "QueryDebugProcessMemory"},
        {0x6A, "ReadDebugProcessMemory"}, {0x6B, "WriteDebugProcessMemory"}, {0x6C, "SetHardwareBreakPoint"},
        {0x6D, "GetDebugThreadParam"}, {0x6F, "GetSystemInfo"}, {0x70, "CreatePort"}, {0x71, "ManageNamedPort"},
        {0x72, "ConnectToPort"}, {0x73, "SetProcessMemoryPermission"}, {0x74, "MapProcessMemory"},
        {0x75, "UnmapProcessMemory"}, {0x76, "QueryProcessMemory"}, {0x77, "MapProcessCodeMemory"},
        {0x78, "UnmapProcessCodeMemory"}, {0x79, "CreateProcess"}, {0x7A, "StartProcess"},
        {0x7B, "TerminateProcess"}, {0x7C, "GetProcessInfo"}, {0x7D, "CreateResourceLimit"},
        {0x7E, "SetResourceLimitLimitValue"}, {0x7F, "CallSecureMonitor"}};
    for (auto& [k, v] : t)
        if (k == id) return v;
    return nullptr;
}
}  // namespace

Json parse_npdm(const Bytes& data) {
    if (data.size() < 0x80 || std::memcmp(data.data(), "META", 4) != 0) throw Error("not an NPDM file");
    const uint8_t flags = data[0x0C];
    Json out = Json::object();
    out["name"] = cstr(&data[0x20], 0x10);
    out["product_code"] = cstr(&data[0x30], 0x10);
    out["is_64bit"] = (bool)(flags & 1);
    static const char* spaces[4] = {"32-bit", "64-bit (36-bit, old)", "32-bit (no reserved region)", "64-bit (39-bit)"};
    unsigned as = (flags >> 1) & 7;
    out["address_space"] = as < 4 ? std::string(spaces[as]) : std::to_string(as);
    out["main_thread_priority"] = data[0x0E];
    out["main_thread_core"] = data[0x0F];
    out["system_resource_size"] = rd32(data, 0x14);
    out["version"] = rd32(data, 0x18);
    out["main_thread_stack_size"] = rd32(data, 0x1C);

    const uint32_t aci_off = rd32(data, 0x70), aci_size = rd32(data, 0x74);
    if ((uint64_t)aci_off + aci_size > data.size()) throw Error("NPDM: ACI0 outside the file");
    Bytes aci(data.begin() + aci_off, data.begin() + aci_off + aci_size);
    if (aci.size() < 0x38 || std::memcmp(aci.data(), "ACI0", 4) != 0) throw Error("NPDM has no ACI0 section");
    out["program_id"] = std::format("{:016X}", rd64(aci, 0x10));
    const uint32_t sac_off = rd32(aci, 0x28), sac_size = rd32(aci, 0x2C), kac_off = rd32(aci, 0x30), kac_size = rd32(aci, 0x34);

    std::vector<std::string> access, host;
    for (size_t i = sac_off; i < (size_t)sac_off + sac_size && i < aci.size();) {
        uint8_t ctrl = aci[i];
        size_t n = (ctrl & 7) + 1;
        std::string name;
        for (size_t k = i + 1; k < i + 1 + n && k < (size_t)sac_off + sac_size && k < aci.size(); k++)
            name += aci[k] < 0x80 ? (char)aci[k] : '?';
        (ctrl & 0x80 ? host : access).push_back(name);
        i += 1 + n;
    }
    std::sort(access.begin(), access.end());
    std::sort(host.begin(), host.end());
    Json svc = Json::object();
    svc["access"] = Json::array();
    for (auto& s : access) svc["access"].push(s);
    svc["host"] = Json::array();
    for (auto& s : host) svc["host"].push(s);
    out["services"] = svc;

    std::set<unsigned> calls;
    for (size_t i = kac_off; i + 4 <= (size_t)kac_off + (kac_size & ~3u) && i + 4 <= aci.size(); i += 4) {
        uint32_t v = rd32(aci, i);
        int kind = 0;
        for (uint32_t t = v; t & 1; t >>= 1) kind++;
        if (kind == 3) {
            Json ti = Json::object();
            ti["lowest_priority"] = (v >> 4) & 0x3F;
            ti["highest_priority"] = (v >> 10) & 0x3F;
            ti["min_core"] = (v >> 16) & 0xFF;
            ti["max_core"] = (v >> 24) & 0xFF;
            out["thread_info"] = ti;
        } else if (kind == 4) {
            uint32_t mask = (v >> 5) & 0xFFFFFF, index = (v >> 29) & 7;
            for (unsigned bit = 0; bit < 24; bit++)
                if (mask & (1u << bit)) calls.insert(index * 24 + bit);
        } else if (kind == 13) {
            out["program_type"] = (v >> 14) & 7;
        } else if (kind == 14) {
            out["kernel_version"] = std::format("{}.{}", (v >> 19) & 0x1FFF, (v >> 15) & 0xF);
        } else if (kind == 15) {
            out["handle_table_size"] = (v >> 16) & 0x3FF;
        }
    }
    Json sc = Json::array();
    for (unsigned s : calls) {
        Json e = Json::object();
        e["id"] = std::format("0x{:02X}", s);
        const char* nm = svc_name(s);
        e["name"] = nm ? std::string(nm) : std::format("Svc0x{:02X}", s);
        sc.push(e);
    }
    out["syscalls"] = sc;
    return out;
}

// ---------------------------------------------------------------- ExeFS report
Json analyse_exefs(const std::map<std::string, Bytes>& files, const fs::path& analysis_dir) {
    fs::create_directories(analysis_dir);
    Json report = Json::object();
    for (const auto& [name, data] : files) {
        Json rec = Json::object();
        rec["size"] = (uint64_t)data.size();
        rec["sha256"] = Sha256::hex_of(data.data(), data.size());
        if (name.size() > 5 && name.ends_with(".npdm")) {
            Json info = parse_npdm(data);
            write_text(analysis_dir / (name + ".json"), info.dump());
            rec["kind"] = "npdm";
            std::printf("  %-10s npdm: %zu syscalls, %zu services\n", name.c_str(), info.at("syscalls").arr.size(),
                        info.at("services").at("access").arr.size());
        } else if (data.size() >= 4 && std::memcmp(data.data(), "NSO0", 4) == 0) {
            Json info = dump_nso(name, data, analysis_dir);
            Json bad = Json::array();
            for (const Json& s : info.at("segments").arr)
                if (s.at("hash_ok").kind == Json::Bool && !s.at("hash_ok").b) bad.push(s.at("name").s);
            rec["kind"] = "nso";
            rec["build_id"] = info.at("build_id");
            rec["image_size"] = info.at("image_size");
            rec["segment_hash_failures"] = bad;
            std::printf("  %-10s nso: image %7.1f MiB, %lld exports / %lld imports%s\n", name.c_str(),
                        info.at("image_size").i / 1048576.0, (long long)info.at("symbols").at("exported").i,
                        (long long)info.at("symbols").at("imported").i, bad.arr.empty() ? "" : "  SEGMENT HASH MISMATCH");
        } else {
            rec["kind"] = "other";
        }
        report[name] = rec;
    }
    std::fflush(stdout);
    return report;
}

}  // namespace b3s
