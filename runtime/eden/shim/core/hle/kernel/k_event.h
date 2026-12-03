// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for the Eden header of the same path: only what its nvdrv and nvnflinger sources use.
#pragma once
#include "core/hle/kernel/kernel.h"

namespace Kernel {
class KReadableEvent {
public:
    void* host{};
};

// Wraps an event object owned by the runtime.
class KEvent {
public:
    KEvent();
    ~KEvent();
    void Signal(KernelCore&);
    void Clear(KernelCore&);
    KReadableEvent& GetReadableEvent() { return readable; }

private:
    KReadableEvent readable;
};
} // namespace Kernel
