#pragma once
// HIPC/CMIF request handling for high-level (C++) service implementations.
//
// The guest writes a HIPC message (header, handles, buffer descriptors, data) into
// its TLS or a user buffer and calls svcSendSyncRequest. Instead of forwarding it to
// a server process, the runtime decodes it, calls the matching C++ handler, and
// writes the reply back in place.
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "kernel.hpp"

namespace rt {

struct Buf {
    uint64_t addr = 0, size = 0;
};

class ServiceObject;

struct IpcCtx {
    uint32_t cmd = 0;
    uint32_t result = 0;
    bool handled = true;

    // request
    const uint8_t* in = nullptr;
    size_t in_size = 0, in_pos = 0;
    uint64_t pid = 0;
    std::vector<uint32_t> copy_in, move_in, in_objects;
    std::vector<Buf> x, a, b, w, c;

    // reply
    std::vector<uint8_t> out;
    std::vector<uint32_t> copy_out, move_out;
    std::vector<std::shared_ptr<ServiceObject>> out_objects;

    template <class T>
    T pop() {
        in_pos = (in_pos + alignof(T) - 1) & ~(alignof(T) - 1);
        T v{};
        if (in_pos + sizeof(T) <= in_size) std::memcpy(&v, in + in_pos, sizeof(T));
        in_pos += sizeof(T);
        return v;
    }
    template <class T>
    void push(const T& v) {
        size_t pos = (out.size() + alignof(T) - 1) & ~(alignof(T) - 1);
        out.resize(pos + sizeof(T));
        std::memcpy(out.data() + pos, &v, sizeof(T));
    }
    void push_object(std::shared_ptr<ServiceObject> o) { out_objects.push_back(std::move(o)); }
    std::string pop_name8();  // 8-byte service name

    // Buffer helpers: "in" buffers come from A or X descriptors, "out" from B or C.
    Buf in_buf(size_t i) const;
    Buf out_buf(size_t i) const;
    void write_out(size_t i, const void* data, size_t size);
    std::vector<uint8_t> read_in(size_t i) const;
};

class ServiceObject {
public:
    explicit ServiceObject(std::string name) : name_(std::move(name)) {}
    virtual ~ServiceObject() = default;
    const std::string& name() const { return name_; }
    virtual uint16_t pointer_buffer_size() const { return 0x1000; }
    // Dispatches ctx.cmd; returns false if the command is not implemented.
    virtual bool handle(IpcCtx& ctx);

protected:
    using Handler = std::function<void(IpcCtx&)>;
    void on(uint32_t cmd, const char* what, Handler h) { cmds_[cmd] = {what, std::move(h)}; }
    // Commands that only need to return success.
    void stub(uint32_t cmd, const char* what) { on(cmd, what, [](IpcCtx&) {}); }

private:
    std::string name_;
    std::map<uint32_t, std::pair<const char*, Handler>> cmds_;
};

// One client session: either a single object, or (after ConvertCurrentObjectToDomain)
// a table of objects addressed by id.
struct SessionState {
    std::shared_ptr<ServiceObject> root;
    bool domain = false;
    std::map<uint32_t, std::shared_ptr<ServiceObject>> objects;
    uint32_t next_id = 1;
};

struct KSession : KObject {
    std::shared_ptr<SessionState> st;
    const char* kind() const override { return "session"; }
};

// Handles one request in guest memory at msg (size bytes) on the given session.
void ipc_process(CPU* c, KSession& s, uint64_t msg, uint64_t size);

// Service registry (services/*.cpp)
std::shared_ptr<ServiceObject> make_service(const std::string& name);
void register_service(const std::string& name, std::function<std::shared_ptr<ServiceObject>()> factory);
std::shared_ptr<ServiceObject> make_named_port(const std::string& name);
uint32_t new_session_handle(std::shared_ptr<ServiceObject> o);

}  // namespace rt
