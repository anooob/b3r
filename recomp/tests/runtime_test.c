/* Minimal runtime for differential tests: function lookup plus traps that abort the current test. */
#include <setjmp.h>
#include <stdio.h>

#include "functions.h"

jmp_buf b3_test_jmp;
char b3_test_msg[256];

static b3_fn lookup(uint64_t a) {
    uint64_t lo = 0, hi = b3_fn_count;
    while (lo < hi) {
        uint64_t mid = (lo + hi) / 2;
        if (b3_fn_addrs[mid] == a) return b3_fn_ptrs[mid];
        if (b3_fn_addrs[mid] < a) lo = mid + 1;
        else hi = mid;
    }
    return 0;
}

static void fail(const char* msg) {
    snprintf(b3_test_msg, sizeof b3_test_msg, "%s", msg);
    longjmp(b3_test_jmp, 1);
}

void rt_call(CPU* c, uint64_t t) {
    b3_fn f = lookup(t);
    if (!f) {
        char m[96];
        snprintf(m, sizeof m, "call to unknown address 0x%llx", (unsigned long long)t);
        fail(m);
    }
    f(c);
}
void rt_dispatch(CPU* c, uint64_t t) { rt_call(c, t); }
void rt_unimpl(CPU* c, uint64_t pc, uint32_t insn) {
    char m[96];
    snprintf(m, sizeof m, "unsupported instruction 0x%08x at 0x%llx", insn, (unsigned long long)pc);
    fail(m);
}
void rt_svc(CPU* c, uint32_t imm, uint64_t pc) { fail("svc"); }
void rt_brk(CPU* c, uint32_t imm, uint64_t pc) { fail("brk/trap"); }
uint64_t rt_cntpct(CPU* c) { return 0; }
uint64_t rt_sysreg_read(CPU* c, uint32_t key, uint64_t pc) { fail("sysreg read"); return 0; }
void rt_sysreg_write(CPU* c, uint32_t key, uint64_t v, uint64_t pc) { fail("sysreg write"); }
