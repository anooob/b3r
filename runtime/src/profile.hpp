// Slow-frame profiler (B3_PROFILE=1, or B3_PROFILE=<ms> for another threshold; default 40 ms).
//
// Every frame the game queues ends a window. When a window is longer than the threshold, the log
// gets one [slow] line with what the window held: page faults on GPU-cached memory, time spent
// waiting for the kernel lock, and every event of 1 ms or more in it, each with its thread:
//   hold    the kernel lock held by a system call or IPC command (other guest threads wait)
//   wait    waiting to take the kernel lock
//   call    an IPC command running without the kernel lock (GPU work, buffer queue, syncpoints)
//   fault   one page-fault handler call
// Every 10 s a [frames] line sums up the frame times. Off, the hooks cost one branch each.
#pragma once
#include <cstdint>

namespace rt::prof {

extern bool g_on;

uint64_t now_ns();
uint64_t from_steady(uint64_t steady_clock_ns);  // to now_ns()'s clock
// Guest thread id of the calling thread for the log (0 = a host thread, such as the GPU's).
void set_thread(uint64_t id);
// An event; kept only if it lasted 1 ms or more. `what` and `detail` are copied.
void event(const char* what, const char* detail, uint64_t start_ns, uint64_t end_ns);
// The game queued a frame.
void frame();
void fault(uint64_t start_ns, uint64_t end_ns);
void lock_wait(const char* detail, uint64_t start_ns, uint64_t end_ns);

// The kernel lock, from the calling thread's view: what holds it and since when.
void hold_begin(const char* detail, const char* detail2 = nullptr);  // detail2: e.g. the IPC command
void hold_pause();   // the lock is released for a while (blocking wait, unlocked section)
void hold_resume();
void hold_end();
const char* hold_detail();

}  // namespace rt::prof
