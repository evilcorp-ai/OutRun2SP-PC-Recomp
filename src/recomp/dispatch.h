#pragma once
#include <stdio.h>
#include "recomp/cpu_state.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RecompDispatchEntry {
    uint32_t    va;
    RecompFunc  fn;
    const char* name;
} RecompDispatchEntry;

extern const RecompDispatchEntry kRecompDispatchTable[];
extern const size_t kRecompDispatchCount;

const RecompDispatchEntry* recomp_lookup_entry(uint32_t va);
RecompFunc recomp_lookup(uint32_t va);

/* Invoke a guest function by VA with clean guest cdecl return address on stack */
int recomp_invoke_va(RecompContext* ctx, uint32_t va);

void recomp_dump_trace(FILE* out);

#ifdef __cplusplus
}
#endif
