#include "ipc.hpp"

#include <algorithm>

#include "memory.hpp"
#include "profile.hpp"
#include "runtime.hpp"

namespace rt {
namespace {

constexpr uint32_t kSFCI = 0x49434653, kSFCO = 0x4F434653;
constexpr uint32_t R_UNKNOWN_DOMAIN_OBJECT = 0x1A60A;  // sf::hipc: object not found

uint32_t new_handle_for_state(std::shared_ptr<SessionState> st) {
    auto ks = std::make_shared<KSession>();
    ks->st = std::move(st);
    return kernel().new_handle(ks);
}

void write_reply(uint64_t msg, uint64_t size, const IpcCtx& ctx, bool domain, const std::vector<uint32_t>& out_ids) {
    Memory& m = memory();
    std::vector<uint8_t> payload;
    auto put32 = [&](uint32_t v) {
        size_t p = payload.size();
        payload.resize(p + 4);
        std::memcpy(payload.data() + p, &v, 4);
    };
    if (domain) {
        put32((uint32_t)out_ids.size());
        put32(0);
        put32(0);
        put32(0);
    }
    put32(kSFCO);
    put32(0);
    put32(ctx.result);
    put32(0);
    if (ctx.result == 0) payload.insert(payload.end(), ctx.out.begin(), ctx.out.end());
    payload.resize((payload.size() + 3) & ~size_t(3));
    if (domain)
        for (uint32_t id : out_ids) put32(id);

    bool special = !ctx.copy_out.empty() || !ctx.move_out.empty();
    uint64_t off = 8;
    if (special) {
        m.write32(msg + off, (uint32_t)(ctx.copy_out.size() << 1) | (uint32_t)(ctx.move_out.size() << 5));
        off += 4;
        for (uint32_t h : ctx.copy_out) { m.write32(msg + off, h); off += 4; }
        for (uint32_t h : ctx.move_out) { m.write32(msg + off, h); off += 4; }
    }
    uint64_t raw = (msg + off + 15) & ~15ull;
    uint32_t ndata = (uint32_t)(payload.size() / 4) + 4;
    if (raw + payload.size() > msg + size) fatal(current_cpu(), "IPC reply does not fit in the message buffer");
    std::memset(m.ptr(msg + off), 0, raw - (msg + off));
    std::memcpy(m.ptr(raw), payload.data(), payload.size());
    m.write32(msg, 0);
    m.write32(msg + 4, ndata | (special ? 0x80000000u : 0));
}

}  // namespace

// ------------------------------------------------------------------ IpcCtx helpers
std::string IpcCtx::pop_name8() {
    char n[9] = {};
    uint64_t v = pop<uint64_t>();
    std::memcpy(n, &v, 8);
    return std::string(n);
}
Buf IpcCtx::in_buf(size_t i) const {
    if (i < a.size() && a[i].size) return a[i];
    if (i < x.size()) return x[i];
    return {};
}
Buf IpcCtx::out_buf(size_t i) const {
    if (i < b.size() && b[i].size) return b[i];
    if (i < c.size()) return c[i];
    return {};
}
void IpcCtx::write_out(size_t i, const void* data, size_t size) {
    Buf bf = out_buf(i);
    size_t n = std::min<uint64_t>(size, bf.size);
    if (n) std::memcpy(memory().ptr(bf.addr), data, n);
}
std::vector<uint8_t> IpcCtx::read_in(size_t i) const {
    Buf bf = in_buf(i);
    std::vector<uint8_t> v(bf.size);
    if (bf.size) std::memcpy(v.data(), memory().ptr(bf.addr), bf.size);
    return v;
}

bool ServiceObject::handle(IpcCtx& ctx) {
    auto it = cmds_.find(ctx.cmd);
    if (it == cmds_.end()) return false;
    if (g_trace) log("[ipc] %s: %u %s", name_.c_str(), ctx.cmd, it->second.first);
    if (prof::g_on) prof::hold_begin(name_.c_str(), it->second.first);  // names the kernel lock's holder
    it->second.second(ctx);
    return true;
}

uint32_t new_session_handle(std::shared_ptr<ServiceObject> o) {
    auto st = std::make_shared<SessionState>();
    st->root = std::move(o);
    return new_handle_for_state(st);
}

// ------------------------------------------------------------------ request processing
void ipc_process(CPU* c, KSession& s, uint64_t msg, uint64_t size) {
    Memory& m = memory();
    auto rd = [&](uint64_t off) { return m.read32(msg + off); };
    uint32_t w0 = rd(0), w1 = rd(4);
    uint32_t type = w0 & 0xFFFF;
    int nx = (w0 >> 16) & 15, na = (w0 >> 20) & 15, nb = (w0 >> 24) & 15, nw = (w0 >> 28) & 15;
    uint32_t ndata = w1 & 0x3FF, cmode = (w1 >> 10) & 15, recv_off = (w1 >> 20) & 0x7FF;
    bool special = w1 >> 31;

    IpcCtx ctx;
    uint64_t off = 8;
    if (special) {
        uint32_t sh = rd(off);
        off += 4;
        if (sh & 1) { ctx.pid = m.read64(msg + off); off += 8; }
        for (uint32_t i = 0; i < ((sh >> 1) & 15); i++, off += 4) ctx.copy_in.push_back(rd(off));
        for (uint32_t i = 0; i < ((sh >> 5) & 15); i++, off += 4) ctx.move_in.push_back(rd(off));
    }
    for (int i = 0; i < nx; i++, off += 8) {
        uint32_t d0 = rd(off), d1 = rd(off + 4);
        ctx.x.push_back({d1 | ((uint64_t)((d0 >> 12) & 15) << 32) | ((uint64_t)((d0 >> 6) & 7) << 36), d0 >> 16});
    }
    auto abw = [&](std::vector<Buf>& v, int n) {
        for (int i = 0; i < n; i++, off += 12) {
            uint32_t d0 = rd(off), d1 = rd(off + 4), d2 = rd(off + 8);
            v.push_back({d1 | ((uint64_t)((d2 >> 28) & 15) << 32) | ((uint64_t)((d2 >> 2) & 7) << 36),
                         d0 | ((uint64_t)((d2 >> 24) & 15) << 32)});
        }
    };
    abw(ctx.a, na);
    abw(ctx.b, nb);
    abw(ctx.w, nw);
    uint64_t data_off = off;
    if (cmode >= 2) {
        int nc = cmode == 2 ? 1 : (int)cmode - 2;
        uint64_t co = recv_off ? recv_off * 4ull : data_off + ndata * 4ull;
        for (int i = 0; i < nc; i++, co += 8) {
            uint32_t d0 = rd(co), d1 = rd(co + 4);
            ctx.c.push_back({d0 | ((uint64_t)(d1 & 0xFFFF) << 32), d1 >> 16});
        }
    }

    if (type == 6) type = 4;
    if (type == 7) type = 5;
    if (type == 2 || type == 15) return;  // Close (CMIF / TIPC): the handle is released by CloseHandle

    if (type >= 16) {  // TIPC (used by sm: since firmware 12): command = type - 16, raw data words
        std::shared_ptr<ServiceObject> target = s.st->root;
        ctx.cmd = type - 16;
        ctx.in = m.ptr(msg + data_off);
        ctx.in_size = ndata * 4ull;
        if (!target->handle(ctx)) fatal(c, "unimplemented TIPC command: %s cmd %u", target->name().c_str(), ctx.cmd);
        for (auto& o : ctx.out_objects) ctx.move_out.push_back(new_session_handle(o));
        bool sp = !ctx.copy_out.empty() || !ctx.move_out.empty();
        uint64_t o = 8;
        if (sp) {
            m.write32(msg + o, (uint32_t)(ctx.copy_out.size() << 1) | (uint32_t)(ctx.move_out.size() << 5));
            o += 4;
            for (uint32_t h : ctx.copy_out) { m.write32(msg + o, h); o += 4; }
            for (uint32_t h : ctx.move_out) { m.write32(msg + o, h); o += 4; }
        }
        m.write32(msg + o, ctx.result);
        if (ctx.result == 0 && !ctx.out.empty()) std::memcpy(m.ptr(msg + o + 4), ctx.out.data(), ctx.out.size());
        uint32_t nd = 1 + (uint32_t)((ctx.out.size() + 3) / 4);
        m.write32(msg, type);
        m.write32(msg + 4, nd | (sp ? 0x80000000u : 0));
        return;
    }

    uint64_t raw = (msg + data_off + 15) & ~15ull;
    uint64_t raw_end = msg + data_off + ndata * 4ull;
    std::shared_ptr<ServiceObject> target = s.st->root;
    bool domain = s.st->domain && type == 4;
    uint64_t payload = raw, payload_size = raw_end > raw ? raw_end - raw : 0;
    if (domain) {
        uint8_t dtype = *m.ptr(raw), nin = *m.ptr(raw + 1);
        uint16_t dsize;
        std::memcpy(&dsize, m.ptr(raw + 2), 2);
        uint32_t obj = m.read32(raw + 4);
        payload = raw + 0x10;
        payload_size = dsize;
        for (int i = 0; i < nin; i++) ctx.in_objects.push_back(m.read32(payload + dsize + 4 * i));
        if (dtype == 2) {  // close object
            s.st->objects.erase(obj);
            write_reply(msg, size, ctx, true, {});
            return;
        }
        auto it = s.st->objects.find(obj);
        if (it == s.st->objects.end()) {
            ctx.result = R_UNKNOWN_DOMAIN_OBJECT;
            write_reply(msg, size, ctx, true, {});
            return;
        }
        target = it->second;
    }
    if (m.read32(payload) != kSFCI) fatal(c, "IPC request to %s without CMIF header (type %u)", target->name().c_str(), type);
    ctx.cmd = m.read32(payload + 8);
    ctx.in = m.ptr(payload + 0x10);
    ctx.in_size = payload_size > 0x10 ? payload_size - 0x10 : 0;

    if (type == 5) {  // control requests on the session itself
        switch (ctx.cmd) {
        case 0:  // ConvertCurrentObjectToDomain
            s.st->domain = true;
            s.st->objects[s.st->next_id] = s.st->root;
            ctx.push<uint32_t>(s.st->next_id++);
            break;
        case 1: {  // CopyFromCurrentDomain
            auto it = s.st->objects.find(ctx.pop<uint32_t>());
            if (it == s.st->objects.end()) ctx.result = R_UNKNOWN_DOMAIN_OBJECT;
            else ctx.move_out.push_back(new_session_handle(it->second));
            break;
        }
        case 2:
        case 4:  // CloneCurrentObject(Ex)
            ctx.move_out.push_back(new_handle_for_state(s.st));
            break;
        case 3: ctx.push<uint16_t>(target->pointer_buffer_size()); break;
        default: fatal(c, "unknown IPC control command %u on %s", ctx.cmd, target->name().c_str());
        }
        if (g_trace) log("[ipc] %s: control %u", target->name().c_str(), ctx.cmd);
        write_reply(msg, size, ctx, false, {});
        return;
    }
    if (type != 4) fatal(c, "unsupported IPC message type %u on %s", type, target->name().c_str());

    static const bool lenient = [] {
        const char* e = std::getenv("B3_LENIENT");
        return e && *e == '1';
    }();
    bool implemented = target->handle(ctx);
    if (!implemented && lenient) {
        log("[ipc] LENIENT: %s cmd %u not implemented, returning success with no output", target->name().c_str(), ctx.cmd);
    } else if (!implemented) {
        std::string args;
        for (size_t i = 0; i < std::min<size_t>(ctx.in_size, 32); i++) {
            char b[4];
            std::snprintf(b, sizeof b, "%02x", ctx.in[i]);
            args += b;
        }
        fatal(c, "unimplemented IPC command: %s cmd %u (args %s, buffers A%zu B%zu X%zu C%zu, from %s)",
              target->name().c_str(), ctx.cmd, args.c_str(), ctx.a.size(), ctx.b.size(), ctx.x.size(), ctx.c.size(),
              describe(c->x[30]).c_str());
    }
    std::vector<uint32_t> ids;
    if (domain) {
        for (auto& o : ctx.out_objects) {
            ids.push_back(s.st->next_id);
            s.st->objects[s.st->next_id++] = o;
        }
    } else {
        for (auto& o : ctx.out_objects) ctx.move_out.push_back(new_session_handle(o));
    }
    write_reply(msg, size, ctx, domain, ids);
}

}  // namespace rt
