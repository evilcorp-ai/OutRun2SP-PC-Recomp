#pragma once
#include <stdint.h>
#include <stddef.h>
#include <math.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef union RecompXmm {
    float    f32[4];
    double   f64[2];
    uint32_t u32[4];
    int32_t  i32[4];
    uint64_t u64[2];
    int64_t  i64[2];
    uint8_t  u8[16];
} RecompXmm;

typedef struct RecompContext {
    uint32_t eax;
    uint32_t ecx;
    uint32_t edx;
    uint32_t ebx;
    uint32_t esp;
    uint32_t ebp;
    uint32_t esi;
    uint32_t edi;

    uint32_t cf;
    uint32_t pf;
    uint32_t af;
    uint32_t zf;
    uint32_t sf;
    uint32_t of;
    uint32_t df;

    uint8_t* mem;

    double   fpu_st[8];
    int32_t  fpu_top;
    uint16_t fpu_cw;
    uint16_t fpu_sw;

    uint64_t  mm[8];
    RecompXmm xmm[8];

    uint64_t call_count;
    uint64_t max_calls;
    int      boot_trace;
    int      stop_requested;
} RecompContext;

typedef void (*RecompFunc)(RecompContext* ctx);

/* Runtime control-flow / I/O callbacks implemented in dispatch.cpp / lindbergh_hw.cpp */
void recomp_call_indirect(RecompContext* ctx, uint32_t target_va);
void recomp_tail_indirect(RecompContext* ctx, uint32_t target_va);
void recomp_trace_enter_impl(RecompContext* ctx, uint32_t va);
void recomp_fatal(RecompContext* ctx, uint32_t va, const char* msg);

uint8_t  recomp_port_in8(RecompContext* ctx, uint16_t port);
uint16_t recomp_port_in16(RecompContext* ctx, uint16_t port);
uint32_t recomp_port_in32(RecompContext* ctx, uint16_t port);
void     recomp_port_out8(RecompContext* ctx, uint16_t port, uint8_t val);
void     recomp_port_out16(RecompContext* ctx, uint16_t port, uint16_t val);
void     recomp_port_out32(RecompContext* ctx, uint16_t port, uint32_t val);

static inline void RECOMP_TRACE_ENTER(RecompContext* ctx, uint32_t va) {
    if (ctx->boot_trace || ctx->max_calls > 0) {
        recomp_trace_enter_impl(ctx, va);
    }
}

/* Parity of low 8 bits (1 if even number of 1-bits) */
static inline uint32_t recomp_parity8(uint8_t v) {
    v ^= (uint8_t)(v >> 4);
    v ^= (uint8_t)(v >> 2);
    v ^= (uint8_t)(v >> 1);
    return (~v) & 1u;
}

/* --- Flag Helpers (8, 16, 32-bit) --- */
#define RECOMP_DEF_FLAG_SETTERS(BITS, UTYPE, STYPE, SIGNMASK)                                   \
static inline void recomp_set_flags_add##BITS(RecompContext* c, UTYPE a, UTYPE b, UTYPE r) {    \
    c->cf = (r < a) ? 1u : 0u;                                                                  \
    c->zf = (r == 0) ? 1u : 0u;                                                                 \
    c->sf = (r & SIGNMASK) ? 1u : 0u;                                                           \
    c->of = (((~(a ^ b)) & (a ^ r)) & SIGNMASK) ? 1u : 0u;                                      \
    c->pf = recomp_parity8((uint8_t)r);                                                         \
}                                                                                               \
static inline void recomp_set_flags_adc##BITS(RecompContext* c, UTYPE a, UTYPE b, uint32_t cin, UTYPE r) { \
    uint64_t full = (uint64_t)a + (uint64_t)b + (uint64_t)(cin & 1u);                           \
    c->cf = (full >> BITS) ? 1u : 0u;                                                           \
    c->zf = (r == 0) ? 1u : 0u;                                                                 \
    c->sf = (r & SIGNMASK) ? 1u : 0u;                                                           \
    c->of = (((~(a ^ b)) & (a ^ r)) & SIGNMASK) ? 1u : 0u;                                      \
    c->pf = recomp_parity8((uint8_t)r);                                                         \
}                                                                                               \
static inline void recomp_set_flags_sub##BITS(RecompContext* c, UTYPE a, UTYPE b, UTYPE r) {    \
    c->cf = (a < b) ? 1u : 0u;                                                                  \
    c->zf = (r == 0) ? 1u : 0u;                                                                 \
    c->sf = (r & SIGNMASK) ? 1u : 0u;                                                           \
    c->of = (((a ^ b) & (a ^ r)) & SIGNMASK) ? 1u : 0u;                                         \
    c->pf = recomp_parity8((uint8_t)r);                                                         \
}                                                                                               \
static inline void recomp_set_flags_sbb##BITS(RecompContext* c, UTYPE a, UTYPE b, uint32_t cin, UTYPE r) { \
    uint64_t full = (uint64_t)b + (uint64_t)(cin & 1u);                                         \
    c->cf = ((uint64_t)a < full) ? 1u : 0u;                                                     \
    c->zf = (r == 0) ? 1u : 0u;                                                                 \
    c->sf = (r & SIGNMASK) ? 1u : 0u;                                                           \
    c->of = (((a ^ b) & (a ^ r)) & SIGNMASK) ? 1u : 0u;                                         \
    c->pf = recomp_parity8((uint8_t)r);                                                         \
}                                                                                               \
static inline void recomp_set_flags_logic##BITS(RecompContext* c, UTYPE r) {                    \
    c->cf = 0u;                                                                                 \
    c->of = 0u;                                                                                 \
    c->zf = (r == 0) ? 1u : 0u;                                                                 \
    c->sf = (r & SIGNMASK) ? 1u : 0u;                                                           \
    c->pf = recomp_parity8((uint8_t)r);                                                         \
}                                                                                               \
static inline void recomp_set_flags_inc##BITS(RecompContext* c, UTYPE a, UTYPE r) {             \
    c->zf = (r == 0) ? 1u : 0u;                                                                 \
    c->sf = (r & SIGNMASK) ? 1u : 0u;                                                           \
    c->of = (a == (UTYPE)(SIGNMASK - 1)) ? 1u : 0u;                                             \
    c->pf = recomp_parity8((uint8_t)r);                                                         \
}                                                                                               \
static inline void recomp_set_flags_dec##BITS(RecompContext* c, UTYPE a, UTYPE r) {             \
    c->zf = (r == 0) ? 1u : 0u;                                                                 \
    c->sf = (r & SIGNMASK) ? 1u : 0u;                                                           \
    c->of = (a == (UTYPE)SIGNMASK) ? 1u : 0u;                                                   \
    c->pf = recomp_parity8((uint8_t)r);                                                         \
}

RECOMP_DEF_FLAG_SETTERS(8,  uint8_t,  int8_t,  0x80u)
RECOMP_DEF_FLAG_SETTERS(16, uint16_t, int16_t, 0x8000u)
RECOMP_DEF_FLAG_SETTERS(32, uint32_t, int32_t, 0x80000000u)

/* --- Condition Predicates --- */
static inline int recomp_cond_o(const RecompContext* c)  { return c->of != 0; }
static inline int recomp_cond_no(const RecompContext* c) { return c->of == 0; }
static inline int recomp_cond_b(const RecompContext* c)  { return c->cf != 0; }
static inline int recomp_cond_ae(const RecompContext* c) { return c->cf == 0; }
static inline int recomp_cond_e(const RecompContext* c)  { return c->zf != 0; }
static inline int recomp_cond_ne(const RecompContext* c) { return c->zf == 0; }
static inline int recomp_cond_be(const RecompContext* c) { return c->cf != 0 || c->zf != 0; }
static inline int recomp_cond_a(const RecompContext* c)  { return c->cf == 0 && c->zf == 0; }
static inline int recomp_cond_s(const RecompContext* c)  { return c->sf != 0; }
static inline int recomp_cond_ns(const RecompContext* c) { return c->sf == 0; }
static inline int recomp_cond_p(const RecompContext* c)  { return c->pf != 0; }
static inline int recomp_cond_np(const RecompContext* c) { return c->pf == 0; }
static inline int recomp_cond_l(const RecompContext* c)  { return (c->sf != c->of); }
static inline int recomp_cond_ge(const RecompContext* c) { return (c->sf == c->of); }
static inline int recomp_cond_le(const RecompContext* c) { return c->zf != 0 || (c->sf != c->of); }
static inline int recomp_cond_g(const RecompContext* c)  { return c->zf == 0 && (c->sf == c->of); }

/* --- Shifts & Rotates --- */
#define RECOMP_DEF_SHIFTS(BITS, UTYPE, STYPE, SIGNMASK)                                         \
static inline UTYPE recomp_shl##BITS(RecompContext* c, UTYPE v, uint8_t cnt) {                  \
    cnt &= 31u;                                                                                 \
    if (cnt == 0) return v;                                                                     \
    UTYPE res = (cnt < BITS) ? (UTYPE)(v << cnt) : 0;                                           \
    c->cf = (cnt <= BITS) ? (uint32_t)((v >> (BITS - cnt)) & 1u) : 0u;                          \
    c->of = (((res & SIGNMASK) ? 1u : 0u) ^ c->cf);                                             \
    c->zf = (res == 0) ? 1u : 0u;                                                               \
    c->sf = (res & SIGNMASK) ? 1u : 0u;                                                         \
    c->pf = recomp_parity8((uint8_t)res);                                                       \
    return res;                                                                                 \
}                                                                                               \
static inline UTYPE recomp_shr##BITS(RecompContext* c, UTYPE v, uint8_t cnt) {                  \
    cnt &= 31u;                                                                                 \
    if (cnt == 0) return v;                                                                     \
    UTYPE res = (cnt < BITS) ? (UTYPE)(v >> cnt) : 0;                                           \
    c->cf = (cnt <= BITS) ? (uint32_t)((v >> (cnt - 1)) & 1u) : 0u;                             \
    c->of = (v & SIGNMASK) ? 1u : 0u;                                                           \
    c->zf = (res == 0) ? 1u : 0u;                                                               \
    c->sf = (res & SIGNMASK) ? 1u : 0u;                                                         \
    c->pf = recomp_parity8((uint8_t)res);                                                       \
    return res;                                                                                 \
}                                                                                               \
static inline UTYPE recomp_sar##BITS(RecompContext* c, UTYPE v, uint8_t cnt) {                  \
    cnt &= 31u;                                                                                 \
    if (cnt == 0) return v;                                                                     \
    STYPE sv = (STYPE)v;                                                                        \
    UTYPE res = (cnt < BITS) ? (UTYPE)(sv >> cnt) : (UTYPE)(sv < 0 ? -1 : 0);                   \
    c->cf = (cnt <= BITS) ? (uint32_t)((sv >> (cnt - 1)) & 1) : (uint32_t)(sv < 0 ? 1 : 0);     \
    c->of = 0u;                                                                                 \
    c->zf = (res == 0) ? 1u : 0u;                                                               \
    c->sf = (res & SIGNMASK) ? 1u : 0u;                                                         \
    c->pf = recomp_parity8((uint8_t)res);                                                       \
    return res;                                                                                 \
}                                                                                               \
static inline UTYPE recomp_rol##BITS(RecompContext* c, UTYPE v, uint8_t cnt) {                  \
    cnt = (uint8_t)((cnt & 31u) % BITS);                                                        \
    if (cnt == 0) return v;                                                                     \
    UTYPE res = (UTYPE)((v << cnt) | (v >> (BITS - cnt)));                                      \
    c->cf = (uint32_t)(res & 1u);                                                               \
    c->of = (((res & SIGNMASK) ? 1u : 0u) ^ c->cf);                                             \
    return res;                                                                                 \
}                                                                                               \
static inline UTYPE recomp_ror##BITS(RecompContext* c, UTYPE v, uint8_t cnt) {                  \
    cnt = (uint8_t)((cnt & 31u) % BITS);                                                        \
    if (cnt == 0) return v;                                                                     \
    UTYPE res = (UTYPE)((v >> cnt) | (v << (BITS - cnt)));                                      \
    c->cf = (res & SIGNMASK) ? 1u : 0u;                                                         \
    c->of = (((res ^ (UTYPE)(res << 1)) & SIGNMASK) ? 1u : 0u);                                 \
    return res;                                                                                 \
}

RECOMP_DEF_SHIFTS(8,  uint8_t,  int8_t,  0x80u)
RECOMP_DEF_SHIFTS(16, uint16_t, int16_t, 0x8000u)
RECOMP_DEF_SHIFTS(32, uint32_t, int32_t, 0x80000000u)

static inline uint16_t recomp_shld16(RecompContext* c, uint16_t dst, uint16_t src, uint8_t cnt) {
    cnt &= 31u;
    if (cnt == 0) return dst;
    uint32_t combined = ((uint32_t)dst << 16) | src;
    uint16_t res = (cnt <= 16) ? (uint16_t)((combined << cnt) >> 16) : 0;
    c->cf = (cnt <= 16) ? ((dst >> (16 - cnt)) & 1u) : 0u;
    c->zf = (res == 0);
    c->sf = (res & 0x8000u) != 0;
    c->pf = recomp_parity8((uint8_t)res);
    return res;
}

static inline uint32_t recomp_shld32(RecompContext* c, uint32_t dst, uint32_t src, uint8_t cnt) {
    cnt &= 31u;
    if (cnt == 0) return dst;
    uint32_t res = (dst << cnt) | (src >> (32 - cnt));
    c->cf = (dst >> (32 - cnt)) & 1u;
    c->zf = (res == 0);
    c->sf = (res & 0x80000000u) != 0;
    c->pf = recomp_parity8((uint8_t)res);
    return res;
}

static inline uint16_t recomp_shrd16(RecompContext* c, uint16_t dst, uint16_t src, uint8_t cnt) {
    cnt &= 31u;
    if (cnt == 0) return dst;
    uint32_t combined = ((uint32_t)src << 16) | dst;
    uint16_t res = (cnt <= 16) ? (uint16_t)(combined >> cnt) : 0;
    c->cf = (cnt <= 16) ? ((dst >> (cnt - 1)) & 1u) : 0u;
    c->zf = (res == 0);
    c->sf = (res & 0x8000u) != 0;
    c->pf = recomp_parity8((uint8_t)res);
    return res;
}

static inline uint32_t recomp_shrd32(RecompContext* c, uint32_t dst, uint32_t src, uint8_t cnt) {
    cnt &= 31u;
    if (cnt == 0) return dst;
    uint32_t res = (dst >> cnt) | (src << (32 - cnt));
    c->cf = (dst >> (cnt - 1)) & 1u;
    c->zf = (res == 0);
    c->sf = (res & 0x80000000u) != 0;
    c->pf = recomp_parity8((uint8_t)res);
    return res;
}

/* --- x87 FPU Helpers --- */
#define FPU_ST(ctx, i) ((ctx)->fpu_st[((ctx)->fpu_top + (i)) & 7])

static inline void fpu_push(RecompContext* ctx, double v) {
    ctx->fpu_top = (ctx->fpu_top - 1) & 7;
    ctx->fpu_st[ctx->fpu_top] = v;
}

static inline double fpu_pop(RecompContext* ctx) {
    double v = ctx->fpu_st[ctx->fpu_top];
    ctx->fpu_top = (ctx->fpu_top + 1) & 7;
    return v;
}

static inline int64_t recomp_fpu_to_i64(RecompContext* ctx, double v) {
    uint16_t rc = (ctx->fpu_cw >> 10) & 3u;
    if (rc == 3) return (int64_t)v; /* truncate */
    if (rc == 1) return (int64_t)floor(v);
    if (rc == 2) return (int64_t)ceil(v);
    return (int64_t)llround(v);
}

static inline void recomp_fcomi(RecompContext* ctx, double a, double b) {
    if (isnan(a) || isnan(b)) {
        ctx->zf = 1u; ctx->pf = 1u; ctx->cf = 1u;
    } else if (a < b) {
        ctx->zf = 0u; ctx->pf = 0u; ctx->cf = 1u;
    } else if (a > b) {
        ctx->zf = 0u; ctx->pf = 0u; ctx->cf = 0u;
    } else {
        ctx->zf = 1u; ctx->pf = 0u; ctx->cf = 0u;
    }
    ctx->of = 0u; ctx->sf = 0u; ctx->af = 0u;
}

static inline void recomp_fucom(RecompContext* ctx, double a, double b) {
    ctx->fpu_sw &= (uint16_t)~0x4500u; /* clear C0(8), C2(10), C3(14) */
    if (isnan(a) || isnan(b)) {
        ctx->fpu_sw |= 0x4500u;
    } else if (a < b) {
        ctx->fpu_sw |= 0x0100u; /* C0=1 */
    } else if (a == b) {
        ctx->fpu_sw |= 0x4000u; /* C3=1 */
    }
}

/* --- MMX Helpers (PSFD00 Sofdec decoder) --- */
static inline int16_t recomp_sat_i16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

static inline uint64_t recomp_paddd(uint64_t a, uint64_t b) {
    int32_t da[2], db[2];
    memcpy(da, &a, 8); memcpy(db, &b, 8);
    da[0] += db[0]; da[1] += db[1];
    uint64_t r; memcpy(&r, da, 8); return r;
}

static inline uint64_t recomp_psubd(uint64_t a, uint64_t b) {
    int32_t da[2], db[2];
    memcpy(da, &a, 8); memcpy(db, &b, 8);
    da[0] -= db[0]; da[1] -= db[1];
    uint64_t r; memcpy(&r, da, 8); return r;
}

static inline uint64_t recomp_paddsw(uint64_t a, uint64_t b) {
    int16_t sa[4], sb[4], sr[4];
    memcpy(sa, &a, 8); memcpy(sb, &b, 8);
    for (int i = 0; i < 4; i++) sr[i] = recomp_sat_i16((int32_t)sa[i] + (int32_t)sb[i]);
    uint64_t r; memcpy(&r, sr, 8); return r;
}

static inline uint64_t recomp_psubsw(uint64_t a, uint64_t b) {
    int16_t sa[4], sb[4], sr[4];
    memcpy(sa, &a, 8); memcpy(sb, &b, 8);
    for (int i = 0; i < 4; i++) sr[i] = recomp_sat_i16((int32_t)sa[i] - (int32_t)sb[i]);
    uint64_t r; memcpy(&r, sr, 8); return r;
}

static inline uint64_t recomp_pmulhw(uint64_t a, uint64_t b) {
    int16_t sa[4], sb[4], sr[4];
    memcpy(sa, &a, 8); memcpy(sb, &b, 8);
    for (int i = 0; i < 4; i++) sr[i] = (int16_t)(((int32_t)sa[i] * (int32_t)sb[i]) >> 16);
    uint64_t r; memcpy(&r, sr, 8); return r;
}

static inline uint64_t recomp_pmaddwd(uint64_t a, uint64_t b) {
    int16_t sa[4], sb[4];
    int32_t sr[2];
    memcpy(sa, &a, 8); memcpy(sb, &b, 8);
    sr[0] = (int32_t)sa[0] * sb[0] + (int32_t)sa[1] * sb[1];
    sr[1] = (int32_t)sa[2] * sb[2] + (int32_t)sa[3] * sb[3];
    uint64_t r; memcpy(&r, sr, 8); return r;
}

static inline uint64_t recomp_packssdw(uint64_t a, uint64_t b) {
    int32_t sa[2], sb[2];
    int16_t sr[4];
    memcpy(sa, &a, 8); memcpy(sb, &b, 8);
    sr[0] = recomp_sat_i16(sa[0]); sr[1] = recomp_sat_i16(sa[1]);
    sr[2] = recomp_sat_i16(sb[0]); sr[3] = recomp_sat_i16(sb[1]);
    uint64_t r; memcpy(&r, sr, 8); return r;
}

static inline uint64_t recomp_psrad(uint64_t a, uint64_t cnt) {
    int32_t sa[2];
    memcpy(sa, &a, 8);
    uint32_t sh = (cnt > 31) ? 31u : (uint32_t)cnt;
    sa[0] >>= sh; sa[1] >>= sh;
    uint64_t r; memcpy(&r, sa, 8); return r;
}

static inline uint64_t recomp_psraw(uint64_t a, uint64_t cnt) {
    int16_t sa[4];
    memcpy(sa, &a, 8);
    uint32_t sh = (cnt > 15) ? 15u : (uint32_t)cnt;
    for (int i = 0; i < 4; i++) sa[i] = (int16_t)(sa[i] >> sh);
    uint64_t r; memcpy(&r, sa, 8); return r;
}

static inline uint64_t recomp_pshufw(uint64_t a, uint8_t imm) {
    uint16_t sa[4], sr[4];
    memcpy(sa, &a, 8);
    for (int i = 0; i < 4; i++) sr[i] = sa[(imm >> (i * 2)) & 3];
    uint64_t r; memcpy(&r, sr, 8); return r;
}

#ifdef __cplusplus
}
#endif
