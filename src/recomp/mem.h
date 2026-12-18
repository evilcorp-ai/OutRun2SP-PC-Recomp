#pragma once
#include "recomp/cpu_state.h"

#ifdef __cplusplus
extern "C" {
#endif

static inline void* MEM_PTR(const RecompContext* ctx, uint32_t va) {
    return (void*)(ctx->mem + (uint64_t)va);
}

static inline uint8_t MEM_R8(const RecompContext* ctx, uint32_t va) {
    return *(const volatile uint8_t*)(ctx->mem + (uint64_t)va);
}

static inline uint16_t MEM_R16(const RecompContext* ctx, uint32_t va) {
    uint16_t v;
    memcpy(&v, ctx->mem + (uint64_t)va, 2);
    return v;
}

static inline uint32_t MEM_R32(const RecompContext* ctx, uint32_t va) {
    uint32_t v;
    memcpy(&v, ctx->mem + (uint64_t)va, 4);
    return v;
}

static inline uint64_t MEM_R64(const RecompContext* ctx, uint32_t va) {
    uint64_t v;
    memcpy(&v, ctx->mem + (uint64_t)va, 8);
    return v;
}

static inline void MEM_W8(RecompContext* ctx, uint32_t va, uint8_t val) {
    *(volatile uint8_t*)(ctx->mem + (uint64_t)va) = val;
}

static inline void MEM_W16(RecompContext* ctx, uint32_t va, uint16_t val) {
    memcpy(ctx->mem + (uint64_t)va, &val, 2);
}

static inline void MEM_W32(RecompContext* ctx, uint32_t va, uint32_t val) {
    memcpy(ctx->mem + (uint64_t)va, &val, 4);
}

static inline void MEM_W64(RecompContext* ctx, uint32_t va, uint64_t val) {
    memcpy(ctx->mem + (uint64_t)va, &val, 8);
}

static inline float MEM_RF32(const RecompContext* ctx, uint32_t va) {
    float v;
    memcpy(&v, ctx->mem + (uint64_t)va, 4);
    return v;
}

static inline double MEM_RF64(const RecompContext* ctx, uint32_t va) {
    double v;
    memcpy(&v, ctx->mem + (uint64_t)va, 8);
    return v;
}

static inline void MEM_WF32(RecompContext* ctx, uint32_t va, float val) {
    memcpy(ctx->mem + (uint64_t)va, &val, 4);
}

static inline void MEM_WF64(RecompContext* ctx, uint32_t va, double val) {
    memcpy(ctx->mem + (uint64_t)va, &val, 8);
}

static inline RecompXmm recomp_load_xmm(const RecompContext* ctx, uint32_t va) {
    RecompXmm v;
    memcpy(&v, ctx->mem + (uint64_t)va, 16);
    return v;
}

static inline void recomp_store_xmm(RecompContext* ctx, uint32_t va, RecompXmm val) {
    memcpy(ctx->mem + (uint64_t)va, &val, 16);
}

static inline double recomp_load_f80(const RecompContext* ctx, uint32_t va) {
    uint8_t b[10];
    memcpy(b, ctx->mem + (uint64_t)va, 10);
    uint64_t mant;
    memcpy(&mant, b, 8);
    uint16_t exp_sign;
    memcpy(&exp_sign, b + 8, 2);
    int sign = (exp_sign & 0x8000u) ? -1 : 1;
    int exp = (int)(exp_sign & 0x7FFFu);
    if (exp == 0 && mant == 0) return sign < 0 ? -0.0 : 0.0;
    if (exp == 0x7FFF) return NAN;
    double val = ldexp((double)mant / (double)(1ULL << 63), exp - 16383);
    return sign < 0 ? -val : val;
}

static inline void recomp_store_f80(RecompContext* ctx, uint32_t va, double val) {
    uint8_t b[10] = {0};
    if (val != 0.0) {
        int sign = val < 0.0 ? 1 : 0;
        double av = sign ? -val : val;
        int exp = 0;
        double frac = frexp(av, &exp); /* [0.5, 1.0) */
        uint64_t mant = (uint64_t)(frac * (double)(1ULL << 63) * 2.0);
        uint16_t exp_sign = (uint16_t)(((sign & 1) << 15) | ((exp + 16382) & 0x7FFF));
        memcpy(b, &mant, 8);
        memcpy(b + 8, &exp_sign, 2);
    }
    memcpy(ctx->mem + (uint64_t)va, b, 10);
}

static inline void RECOMP_PUSH16(RecompContext* ctx, uint16_t val) {
    ctx->esp -= 2u;
    MEM_W16(ctx, ctx->esp, val);
}

static inline void RECOMP_PUSH32(RecompContext* ctx, uint32_t val) {
    ctx->esp -= 4u;
    MEM_W32(ctx, ctx->esp, val);
}

static inline uint16_t RECOMP_POP16(RecompContext* ctx) {
    uint16_t v = MEM_R16(ctx, ctx->esp);
    ctx->esp += 2u;
    return v;
}

static inline uint32_t RECOMP_POP32(RecompContext* ctx) {
    uint32_t v = MEM_R32(ctx, ctx->esp);
    ctx->esp += 4u;
    return v;
}

#define RECOMP_POP32_RET(ctx) do { (ctx)->esp += 4u; return; } while (0)

/* --- String Ops --- */
static inline void recomp_rep_movsd(RecompContext* ctx) {
    int32_t step = ctx->df ? -4 : 4;
    while (ctx->ecx != 0) {
        MEM_W32(ctx, ctx->edi, MEM_R32(ctx, ctx->esi));
        ctx->esi += (uint32_t)step;
        ctx->edi += (uint32_t)step;
        ctx->ecx--;
    }
}

static inline void recomp_rep_stosd(RecompContext* ctx) {
    int32_t step = ctx->df ? -4 : 4;
    while (ctx->ecx != 0) {
        MEM_W32(ctx, ctx->edi, ctx->eax);
        ctx->edi += (uint32_t)step;
        ctx->ecx--;
    }
}

static inline void recomp_repe_cmpsb(RecompContext* ctx) {
    int32_t step = ctx->df ? -1 : 1;
    while (ctx->ecx != 0) {
        uint8_t a = MEM_R8(ctx, ctx->esi);
        uint8_t b = MEM_R8(ctx, ctx->edi);
        uint8_t r = (uint8_t)(a - b);
        recomp_set_flags_sub8(ctx, a, b, r);
        ctx->esi += (uint32_t)step;
        ctx->edi += (uint32_t)step;
        ctx->ecx--;
        if (!ctx->zf) break;
    }
}

static inline void recomp_repne_scasb(RecompContext* ctx) {
    int32_t step = ctx->df ? -1 : 1;
    uint8_t al = (uint8_t)ctx->eax;
    while (ctx->ecx != 0) {
        uint8_t b = MEM_R8(ctx, ctx->edi);
        uint8_t r = (uint8_t)(al - b);
        recomp_set_flags_sub8(ctx, al, b, r);
        ctx->edi += (uint32_t)step;
        ctx->ecx--;
        if (ctx->zf) break;
    }
}

#ifdef __cplusplus
}
#endif
