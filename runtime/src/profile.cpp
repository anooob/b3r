#include "profile.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <thread>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "runtime.hpp"

namespace rt::prof {

namespace {

uint64_t threshold_ns() {
    const char* v = std::getenv("B3_PROFILE");
    if (!v || !*v || !std::strcmp(v, "0")) return 0;
    const long ms = std::atol(v);
    return (uint64_t)(ms > 1 ? ms : 40) * 1000000;
}
const uint64_t g_threshold = threshold_ns();
const uint64_t g_t0 = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
constexpr uint64_t kMinEvent = 1000000;  // 1 ms

struct Event {
    uint64_t start, end, thread;
    std::string what;
};

std::mutex g_m;
std::vector<Event> g_events;
uint64_t g_last_frame = 0, g_frame_no = 0;
// Summary over the current 10 s.
uint64_t g_sum_start = 0, g_sum_frames = 0, g_sum_slow = 0, g_sum_over33 = 0, g_sum_max = 0;
std::atomic<uint64_t> g_faults{0}, g_fault_ns{0}, g_lockwait_ns{0};

// Reports are written by a thread of their own: the game thread that queues a frame holds the
// kernel lock, and writing the log there would itself stall every guest thread.
std::mutex g_out_m;
std::condition_variable g_out_cv;
std::string g_out;

void out(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread([] {
            for (;;) {
                std::string s;
                {
                    std::unique_lock l(g_out_m);
                    g_out_cv.wait(l, [] { return !g_out.empty(); });
                    s.swap(g_out);
                }
                s.pop_back();  // the last newline: log() adds one
                log("%s", s.c_str());
            }
        }).detach();
    });
    {
        std::lock_guard l(g_out_m);
        g_out += buf;
        g_out += '\n';
    }
    g_out_cv.notify_one();
}

thread_local uint64_t t_thread = 0;
thread_local uint64_t t_hold_start = 0;  // 0 = not held (or paused)
thread_local bool t_held = false;
thread_local std::string t_detail;

}  // namespace

bool g_on = g_threshold != 0;

uint64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
               .count() - g_t0;
}

uint64_t from_steady(uint64_t t) { return t > g_t0 ? t - g_t0 : 0; }

void set_thread(uint64_t id) { t_thread = id; }

void event(const char* what, const char* detail, uint64_t start, uint64_t end) {
    if (!g_on || end - start < kMinEvent) return;
    std::string s = what;
    if (detail && *detail) s += ' ', s += detail;
    std::lock_guard g(g_m);
    g_events.push_back({start, end, t_thread, std::move(s)});
}

void fault(uint64_t start, uint64_t end) {
    g_faults.fetch_add(1, std::memory_order_relaxed);
    g_fault_ns.fetch_add(end - start, std::memory_order_relaxed);
    event("fault", nullptr, start, end);
}

void lock_wait(const char* detail, uint64_t start, uint64_t end) {
    g_lockwait_ns.fetch_add(end - start, std::memory_order_relaxed);
    event("wait", detail, start, end);
}

void hold_begin(const char* detail, const char* detail2) {
    t_detail = detail ? detail : "";
    if (detail2) t_detail += ' ', t_detail += detail2;
    if (!t_held) t_held = true, t_hold_start = now_ns();
}

void hold_pause() {
    if (!t_held || !t_hold_start) return;
    event("hold", t_detail.c_str(), t_hold_start, now_ns());
    t_hold_start = 0;
}

void hold_resume() {
    if (t_held && !t_hold_start) t_hold_start = now_ns();
}

void hold_end() {
    hold_pause();
    t_held = false;
}

const char* hold_detail() { return t_detail.c_str(); }

void frame() {
    const uint64_t now = now_ns();
    const uint64_t faults = g_faults.exchange(0), fault_ns = g_fault_ns.exchange(0), lw = g_lockwait_ns.exchange(0);
    std::vector<Event> evs;
    uint64_t start, no;
    {
        std::lock_guard g(g_m);
        start = g_last_frame;
        no = ++g_frame_no;
        g_last_frame = now;
        evs.swap(g_events);  // events are added as they end, so none belongs to the next window
        if (!start) return;
        const uint64_t d = now - start;
        if (!g_sum_start) g_sum_start = start;
        g_sum_frames++;
        if (d > 34000000) g_sum_over33++;
        if (d >= g_threshold) g_sum_slow++;
        g_sum_max = std::max(g_sum_max, d);
        if (now - g_sum_start >= 10000000000ull) {
            out("[frames] %.0f s: %llu frames (%.1f fps), %llu over 34 ms, %llu over %llu ms, longest %.1f ms",
                now / 1e9, (unsigned long long)g_sum_frames, g_sum_frames * 1e9 / (now - g_sum_start),
                (unsigned long long)g_sum_over33, (unsigned long long)g_sum_slow,
                (unsigned long long)(g_threshold / 1000000), g_sum_max / 1e6);
            g_sum_start = now, g_sum_frames = g_sum_slow = g_sum_over33 = g_sum_max = 0;
        }
    }
    const uint64_t d = now - start;
    if (d < g_threshold) return;
    out("[slow] frame %llu at %.3f s: %.1f ms; %llu faults (%.1f ms), kernel lock waits %.1f ms", (unsigned long long)no,
        start / 1e9, d / 1e6, (unsigned long long)faults, fault_ns / 1e6, lw / 1e6);
    std::sort(evs.begin(), evs.end(), [](const Event& a, const Event& b) { return a.start < b.start; });
    int shown = 0;
    for (auto& e : evs) {
        if (e.end < start) continue;
        if (++shown > 40) {
            out("    ...");
            break;
        }
        out("    %+8.1f ms %7.1f ms  thread %3llx  %s", ((double)e.start - (double)start) / 1e6, (e.end - e.start) / 1e6,
            (unsigned long long)e.thread, e.what.c_str());
    }
}

}  // namespace rt::prof
