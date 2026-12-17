/*
 * Runtime for code translated from game.exe by x86toc.py.
 *
 * Guest memory is the game's own 32-bit address space, kept little-endian. Every access
 * goes through rd/wr helpers: on the PC test build guest address == host address; on the
 * 360 build these become "host base + address" with byte-swapped loads/stores.
 */
#ifndef GWG_RUNTIME_H
#define GWG_RUNTIME_H
#include <stdint.h>
#include <string.h>
#include <math.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t  s32;
typedef uint64_t u64;
typedef int64_t  s64;

typedef union { float f[4]; u32 u[4]; double d[2]; u64 q[2]; u16 w[8]; u8 b[16]; } xmm_t;

/* register file handed between translated functions (and to the test harness) */
typedef struct cpu {
    u32 eax, ecx, edx, ebx, esp, ebp, esi, edi;
    xmm_t xmm[8];
    /* x87 FPU: eight 64-bit registers (extended precision is not emulated), TOP, status and control words */
    double fp[8];
    u32 top, fsw, fcw;
} cpu_t;

/* base of the guest's thread information block: fs:[x] reads/writes guest memory at g_fs_base + x */
#define DFSTEP(n) (df ? (u32)-(n) : (u32)(n))   /* string-instruction step: direction flag */
#ifdef GWG_TRACE      /* lockstep debugging: the harness records registers before every translated instruction */
void trace_hook(u32 addr, u32 eax, u32 ecx, u32 edx, u32 ebx, u32 esp, u32 ebp, u32 esi, u32 edi);
#define TRACE(a) trace_hook(a, eax, ecx, edx, ebx, esp, ebp, esi, edi);
#else
#define TRACE(a)
#endif
extern u32 g_fs_base;
void rt_cpuid(cpu_t *c);   /* answers CPUID for the guest: the platform layer decides which CPU the game thinks it runs on */
/* what the guest would have faulted on (divide error, int3, wild jump): the harness treats a fault as "input not meaningful" */
#define GUEST_FAULT() (*(volatile int *)0 = 1)

#ifndef GUEST_BASE
#define GUEST_BASE 0   /* PC test build: guest address == host address */
#endif
#define HP(a) ((u8 *)(uintptr_t)(GUEST_BASE) + (u32)(a))

static inline u32 rd8(u32 a)  { return *HP(a); }
static inline u32 rd16(u32 a) { u16 v; memcpy(&v, HP(a), 2); return v; }
static inline u32 rd32(u32 a) { u32 v; memcpy(&v, HP(a), 4); return v; }
static inline void wr8(u32 a, u32 v)  { *HP(a) = (u8)v; }
static inline void wr16(u32 a, u32 v) { u16 t = (u16)v; memcpy(HP(a), &t, 2); }
static inline void wr32(u32 a, u32 v) { memcpy(HP(a), &v, 4); }
static inline float rdf(u32 a) { float f; memcpy(&f, HP(a), 4); return f; }
static inline void wrf(u32 a, float f) { memcpy(HP(a), &f, 4); }
static inline void rd128(u32 a, xmm_t *x) { memcpy(x, HP(a), 16); }
static inline void wr128(u32 a, const xmm_t *x) { memcpy(HP(a), x, 16); }

static inline u32 f2u(float f) { u32 u; memcpy(&u, &f, 4); return u; }
static inline float u2f(u32 u) { float f; memcpy(&f, &u, 4); return f; }

static inline u64 rd64(u32 a) { u64 v; memcpy(&v, HP(a), 8); return v; }
static inline void wr64(u32 a, u64 v) { memcpy(HP(a), &v, 8); }
static inline double rdd(u32 a) { double d; memcpy(&d, HP(a), 8); return d; }
static inline void wrd(u32 a, double d) { memcpy(HP(a), &d, 8); }

static inline int parity8(u32 v) { v &= 0xff; v ^= v >> 4; v ^= v >> 2; v ^= v >> 1; return !(v & 1); }

/* width helpers: w = 8, 16, 32 */
#define MASK(w) ((w) == 32 ? 0xffffffffu : ((1u << (w)) - 1))
#define SIGN(v, w) (((v) >> ((w) - 1)) & 1)

/* x86 float -> int conversions (out of range gives 0x80000000, like the hardware) */
static inline u32 cvtt_f2i(float f)
{
    if (!(f > -2147483904.0f && f < 2147483648.0f)) return 0x80000000u;
    return (u32)(s32)f;
}
static inline u32 cvt_f2i(float f)   /* round to nearest even (default MXCSR) */
{
    if (!(f > -2147483904.0f && f < 2147483648.0f)) return 0x80000000u;
    return (u32)(s32)nearbyintf(f);
}

/* SSE min/max return the second operand when either is NaN or both are zero */
static inline float sse_min(float a, float b) { return a < b ? a : b; }
static inline float sse_max(float a, float b) { return a > b ? a : b; }

/* ---------------------------------------------------------------- x87 */
/* Windows starts programs with 53-bit precision; Direct3D 8 switches the FPU to 24-bit unless the
   device is created with D3DCREATE_FPU_PRESERVE. Define X87_SINGLE to round every result to float. */
#ifdef X87_SINGLE
#define FPR(x) ((double)(float)(x))
#else
#define FPR(x) (x)
#endif
#define ST(i) (c->fp[(c->top + (i)) & 7])
static inline void fpush(cpu_t *c, double v) { c->top = (c->top - 1) & 7; c->fp[c->top] = v; }
static inline void fpop(cpu_t *c) { c->top = (c->top + 1) & 7; }
#define FSW_C0 0x0100u
#define FSW_C2 0x0400u
#define FSW_C3 0x4000u
/* FCOM family: C3 C2 C0 = 100 equal, 000 greater, 001 less, 111 unordered */
static inline void fcom_flags(cpu_t *c, double a, double b)
{
    u32 f = c->fsw & ~(FSW_C0 | FSW_C2 | FSW_C3);
    if (a != a || b != b) f |= FSW_C0 | FSW_C2 | FSW_C3;
    else if (a < b) f |= FSW_C0;
    else if (a == b) f |= FSW_C3;
    c->fsw = f;
}
/* float -> integer with the FPU's rounding control (bits 10-11 of the control word) */
static inline double fp_round(double v, u32 rc)
{
    switch (rc & 3) {
    case 1: return floor(v);
    case 2: return ceil(v);
    case 3: return trunc(v);
    default: return nearbyint(v);
    }
}
static inline u64 fist(double v, u32 rc, int bits)
{
    double r = fp_round(v, rc);
    if (bits == 16) { if (!(r >= -32768.0 && r <= 32767.0)) return 0x8000u; return (u64)(u16)(int16_t)r; }
    if (bits == 32) { if (!(r >= -2147483648.0 && r <= 2147483647.0)) return 0x80000000u; return (u32)(s32)r; }
    if (!(r >= -9223372036854775808.0 && r < 9223372036854775808.0)) return 0x8000000000000000ull;
    return (u64)(s64)r;
}
/* 80-bit extended <-> double (used by fld/fstp m80) */
static inline double ld80(u32 a)
{
    u64 m = rd64(a); u32 se = rd16(a + 8);
    int e = se & 0x7fff; double sgn = (se & 0x8000) ? -1.0 : 1.0;
    if (e == 0x7fff) return (m << 1) ? NAN : sgn * INFINITY;
    if (e == 0 && m == 0) return sgn * 0.0;
    return sgn * ldexp((double)m, e - 16383 - 63);
}
static inline void st80(u32 a, double v)
{
    u32 se = signbit(v) ? 0x8000u : 0; u64 m = 0; int e = 0;
    if (v != v) { e = 0x7fff; m = 0xC000000000000000ull; }
    else if (isinf(v)) { e = 0x7fff; m = 0x8000000000000000ull; }
    else if (v != 0.0) {
        int ex; double f = frexp(fabs(v), &ex);       /* f in [0.5, 1) */
        m = (u64)ldexp(f, 64); e = ex - 1 + 16383;
    }
    wr64(a, m); wr16(a + 8, se | (u32)e);
}


#endif
