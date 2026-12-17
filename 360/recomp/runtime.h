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

typedef union { float f[4]; u32 u[4]; } xmm_t;

/* register file handed between translated functions (and to the test harness) */
typedef struct cpu {
    u32 eax, ecx, edx, ebx, esp, ebp, esi, edi;
    xmm_t xmm[8];
} cpu_t;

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

#endif
