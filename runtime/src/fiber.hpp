#pragma once
#include <cstdint>

#include "b3cpu.h"

namespace rt {

bool is_fiber_dispatch(uint64_t fn);  // is this nn::os::detail::DispatchFiberContext?
void fiber_dispatch(CPU* c);          // host replacement for it
// Guest stack memory goes away: drop the host fibers suspended on it.
void fiber_release_range(uint64_t addr, uint64_t size);

}  // namespace rt
