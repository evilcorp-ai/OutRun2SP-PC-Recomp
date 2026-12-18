#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "recomp/dispatch.h"
#include "recomp/mem.h"

#define RECOMP_SEH_STOP_MAX_CALLS 0xE0524501u
#define RECOMP_SEH_FATAL          0xE0524502u

namespace {
constexpr size_t kTraceRingSize = 64;
thread_local uint32_t g_trace_ring[kTraceRingSize] = {};
thread_local size_t g_trace_head = 0;
}

const RecompDispatchEntry* recomp_lookup_entry(uint32_t va) {
    size_t lo = 0;
    size_t hi = kRecompDispatchCount;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        uint32_t mid_va = kRecompDispatchTable[mid].va;
        if (mid_va == va) {
            return &kRecompDispatchTable[mid];
        }
        if (mid_va < va) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return nullptr;
}

RecompFunc recomp_lookup(uint32_t va) {
    const RecompDispatchEntry* e = recomp_lookup_entry(va);
    return e ? e->fn : nullptr;
}

void recomp_dump_trace(FILE* out) {
    fprintf(out, "Recent guest call trace (oldest -> newest):\n");
    for (size_t i = 0; i < kTraceRingSize; ++i) {
        size_t idx = (g_trace_head + i) % kTraceRingSize;
        uint32_t va = g_trace_ring[idx];
        if (va == 0) continue;
        const RecompDispatchEntry* e = recomp_lookup_entry(va);
        fprintf(out, "  0x%08x  %s\n", va, e ? e->name : "<unknown>");
    }
}

extern "C" {

void recomp_trace_enter_impl(RecompContext* ctx, uint32_t va) {
    g_trace_ring[g_trace_head] = va;
    g_trace_head = (g_trace_head + 1) % kTraceRingSize;

    ctx->call_count++;
    if (ctx->boot_trace && (ctx->call_count <= 80 || (ctx->call_count % 500) == 0)) {
        const RecompDispatchEntry* e = recomp_lookup_entry(va);
        fprintf(stderr, "[TRACE #%llu] 0x%08x %s (esp=0x%08x)\n",
                (unsigned long long)ctx->call_count, va, e ? e->name : "?", ctx->esp);
    }
    if (ctx->max_calls > 0 && ctx->call_count >= ctx->max_calls) {
        ctx->stop_requested = 1;
        RaiseException(RECOMP_SEH_STOP_MAX_CALLS, 0, 0, nullptr);
    }
}

void recomp_call_indirect(RecompContext* ctx, uint32_t target_va) {
    const RecompDispatchEntry* e = recomp_lookup_entry(target_va);
    if (!e) {
        fprintf(stderr, "[FATAL] Indirect call to unmapped guest VA 0x%08x (esp=0x%08x)\n",
                target_va, ctx->esp);
        recomp_dump_trace(stderr);
        RaiseException(RECOMP_SEH_FATAL, 0, 0, nullptr);
    }
    e->fn(ctx);
}

void recomp_tail_indirect(RecompContext* ctx, uint32_t target_va) {
    const RecompDispatchEntry* e = recomp_lookup_entry(target_va);
    if (!e) {
        fprintf(stderr, "[FATAL] Indirect tail jump to unmapped guest VA 0x%08x (esp=0x%08x)\n",
                target_va, ctx->esp);
        recomp_dump_trace(stderr);
        RaiseException(RECOMP_SEH_FATAL, 0, 0, nullptr);
    }
    e->fn(ctx);
}

void recomp_fatal(RecompContext* ctx, uint32_t va, const char* msg) {
    fprintf(stderr, "[FATAL] Guest halt/fatal at 0x%08x: %s (esp=0x%08x)\n", va, msg ? msg : "", ctx->esp);
    recomp_dump_trace(stderr);
    RaiseException(RECOMP_SEH_FATAL, 0, 0, nullptr);
}

int recomp_invoke_va(RecompContext* ctx, uint32_t va) {
    const RecompDispatchEntry* e = recomp_lookup_entry(va);
    if (!e) {
        fprintf(stderr, "[ERROR] Cannot invoke unknown guest VA 0x%08x\n", va);
        return -1;
    }
    /* Push sentinel return address for cdecl call */
    RECOMP_PUSH32(ctx, 0xDEAD0001u);
    e->fn(ctx);
    return 0;
}

} // extern "C"
