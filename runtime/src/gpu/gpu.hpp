#pragma once
#include <memory>

#include "../kernel.hpp"
#include "b3gpu.h"

namespace rt {

// Starts the GPU library on first use (window, renderer, nvdrv, surface flinger). Call it without
// the kernel lock: start-up takes a while and runs on the calling thread.
void gpu_start();

// Events made for the GPU library are boxed shared_ptrs, so guest handles can outlive the library's
// reference.
inline std::shared_ptr<KEvent> gpu_event(void* box) { return *static_cast<std::shared_ptr<KEvent>*>(box); }

}  // namespace rt
