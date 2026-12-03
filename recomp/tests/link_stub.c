/* Link check for a full recompiled module: provides the runtime ABI as stubs and
 * reports the dispatch table. Does not execute any guest code. */
#include <stdio.h>
#include <stdlib.h>

#include "functions.h"

static void die(const char* what, uint64_t a) {
    fprintf(stderr, "stub runtime: %s 0x%llx\n", what, (unsigned long long)a);
    exit(1);
}
void rt_call(CPU* c, uint64_t t) { die("rt_call", t); }
void rt_dispatch(CPU* c, uint64_t t) { die("rt_dispatch", t); }
void rt_unimpl(CPU* c, uint64_t pc, uint32_t insn) { die("unimplemented at", pc); }
void rt_svc(CPU* c, uint32_t imm, uint64_t pc) { die("svc at", pc); }
void rt_brk(CPU* c, uint32_t imm, uint64_t pc) { die("brk at", pc); }
uint64_t rt_cntpct(CPU* c) { return 0; }
uint64_t rt_sysreg_read(CPU* c, uint32_t key, uint64_t pc) { die("sysreg read at", pc); return 0; }
void rt_sysreg_write(CPU* c, uint32_t key, uint64_t v, uint64_t pc) { die("sysreg write at", pc); }

int main(void) {
    printf("linked %llu recompiled functions, first 0x%llx, last 0x%llx\n", (unsigned long long)b3_fn_count,
           (unsigned long long)b3_fn_addrs[0], (unsigned long long)b3_fn_addrs[b3_fn_count - 1]);
    return 0;
}
