/*
 * Differential test for x86toc output: for every translated function, run the ORIGINAL
 * machine code from game.exe and the translated C from identical random states, then
 * compare all registers, xmm registers, the scratch heap, the stack and game.exe's data.
 *
 * game.exe is mapped at its real base (0x400000) without resolving imports (only leaf
 * functions are tested, which never call out). This program is linked at 0x10000000 so
 * that range is free.
 *
 * Usage: harness.exe path\to\game.exe [trials]
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include "runtime.h"
#include "gen_list.h"

#define SCRATCH_SIZE (256 * 1024)
#define STACK_SIZE   (64 * 1024)

static u8 *g_scratch, *g_stack;
static u8 *g_data; static u32 g_data_size;   /* game.exe .data/.bss range */
static u8 *g_snap_scratch, *g_snap_stack, *g_snap_data;

/* indirect calls the translated code cannot resolve (imports etc.): none in this harness */
static volatile int g_hit_external;   /* the translated code called an address that is not one of the translated functions */
int rt_external_call(cpu_t *c, u32 target) { (void)c; (void)target; g_hit_external = 1; return 0; }

/* CPUID: the harness answers with the real CPU, exactly what the original code sees */
void rt_cpuid(cpu_t *c)
{
    u32 a = c->eax, b, cc = c->ecx, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(cc), "=d"(d));
    c->eax = a; c->ebx = b; c->ecx = cc; c->edx = d;
}

/* ---------------------------------------------------------------- native call trampoline */
cpu_t *g_ctx;
u32 g_fs_base;   /* the real TEB of this thread: original and translated code see the same SEH chain */
u32 g_fn, g_host_esp, g_tmp, g_tf;      /* g_tf: start the original under single-step (lockstep trace) */
unsigned short g_fcw_init = 0x27F;     /* Windows default: 53-bit precision, round to nearest, all exceptions masked */
double g_fpin[2];            /* x87 stack the original starts with: ST(0)=g_fpin[0], ST(1)=g_fpin[1] */
unsigned g_fpin_n;
unsigned char g_fpimg[112] __attribute__((aligned(16)));   /* fnsave image taken when the original returns */
static u32 g_safe_esp;   /* a stack pointer inside trial()'s frame, used to resume after a fault/overflow */
extern void native_return(void);
int run_native_asm(void);
__asm__(
    ".text\n"
    ".globl _run_native_asm\n"
    "_run_native_asm:\n"
    "  pushl %ebp\n  pushl %ebx\n  pushl %esi\n  pushl %edi\n"
    "  movl %esp, _g_host_esp\n"
    "  movl _g_ctx, %eax\n"
    "  movups 32(%eax), %xmm0\n  movups 48(%eax), %xmm1\n  movups 64(%eax), %xmm2\n  movups 80(%eax), %xmm3\n"
    "  movups 96(%eax), %xmm4\n  movups 112(%eax), %xmm5\n  movups 128(%eax), %xmm6\n  movups 144(%eax), %xmm7\n"
    "  movl 4(%eax), %ecx\n  movl 8(%eax), %edx\n  movl 12(%eax), %ebx\n  movl 16(%eax), %esp\n"
    "  movl 20(%eax), %ebp\n  movl 24(%eax), %esi\n  movl 28(%eax), %edi\n  movl 0(%eax), %eax\n"
    "  fninit\n  fldcw _g_fcw_init\n"
    "  cmpl $2, _g_fpin_n\n  jb 1f\n  fldl _g_fpin+8\n"
    "1:\n  cmpl $1, _g_fpin_n\n  jb 2f\n  fldl _g_fpin\n"
    "2:\n"
    "  cld\n"
    "  cmpl $0, _g_tf\n  je 3f\n  pushfl\n  orl $0x100, (%esp)\n  popfl\n"
    "3:\n  jmp *_g_fn\n"
    ".globl _native_return\n"
    "_native_return:\n"
    "  movl %eax, _g_tmp\n"
    "  movl _g_ctx, %eax\n"
    "  movl %ecx, 4(%eax)\n  movl %edx, 8(%eax)\n  movl %ebx, 12(%eax)\n  movl %esp, 16(%eax)\n"
    "  movl %ebp, 20(%eax)\n  movl %esi, 24(%eax)\n  movl %edi, 28(%eax)\n"
    "  movl _g_tmp, %ecx\n  movl %ecx, 0(%eax)\n"
    "  movups %xmm0, 32(%eax)\n  movups %xmm1, 48(%eax)\n  movups %xmm2, 64(%eax)\n  movups %xmm3, 80(%eax)\n"
    "  movups %xmm4, 96(%eax)\n  movups %xmm5, 112(%eax)\n  movups %xmm6, 128(%eax)\n  movups %xmm7, 144(%eax)\n"
    "  fnsave _g_fpimg\n  fldcw _g_fcw_init\n"
    "  movl _g_host_esp, %esp\n"
    "  popl %edi\n  popl %esi\n  popl %ebx\n  popl %ebp\n"
    "  xorl %eax, %eax\n  ret\n");

/* ---------------------------------------------------------------- lockstep trace (build with -DGWG_TRACE) */
#ifdef GWG_TRACE
typedef struct { u32 eip, r[8]; } tent;     /* eax ecx edx ebx esp ebp esi edi, before the instruction at eip */
#define MAXT 400000
static tent *g_tn, *g_tt; static int g_ntn, g_ntt, g_tr_on, g_stepping;
void trace_hook(u32 a, u32 eax, u32 ecx, u32 edx, u32 ebx, u32 esp, u32 ebp, u32 esi, u32 edi)
{
    if (!g_tr_on || g_ntt >= MAXT) return;
    tent *e = &g_tt[g_ntt++]; e->eip = a; e->r[0] = eax; e->r[1] = ecx; e->r[2] = edx; e->r[3] = ebx; e->r[4] = esp; e->r[5] = ebp; e->r[6] = esi; e->r[7] = edi;
}
#endif

/* ---------------------------------------------------------------- crash recovery */
static void *g_jb[5];   /* GCC's builtin setjmp: msvcrt's longjmp validates the stack with RtlUnwind and dies with BAD_STACK after a wild jump */
static volatile int g_armed;
static DWORD g_fault_code;

static void fault_jump(void) { __builtin_longjmp(g_jb, 1); }

static LONG CALLBACK on_fault(EXCEPTION_POINTERS *ep)
{
#ifdef GWG_TRACE
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_SINGLE_STEP && g_stepping) {
        CONTEXT *cx = ep->ContextRecord;
        if (cx->Eip == (DWORD)(uintptr_t)native_return) { g_stepping = 0; cx->EFlags &= ~0x100u; return EXCEPTION_CONTINUE_EXECUTION; }
        if (g_ntn < MAXT) {
            tent *e = &g_tn[g_ntn];
            e->eip = cx->Eip; e->r[0] = cx->Eax; e->r[1] = cx->Ecx; e->r[2] = cx->Edx; e->r[3] = cx->Ebx; e->r[4] = cx->Esp; e->r[5] = cx->Ebp; e->r[6] = cx->Esi; e->r[7] = cx->Edi;
            if (!(g_ntn && g_tn[g_ntn - 1].eip == e->eip)) g_ntn++;        /* rep string instructions trap once per iteration: keep the first */
        }
        cx->EFlags |= 0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
#endif
    if (getenv("GWG_DUMP")) printf("    fault %08lX at eip=%08lX esp=%08lX ecx=%08lX edi=%08lX addr=%08lX armed=%d host_esp=%08X\n", (unsigned long)ep->ExceptionRecord->ExceptionCode, (unsigned long)ep->ContextRecord->Eip, (unsigned long)ep->ContextRecord->Esp, (unsigned long)ep->ContextRecord->Ecx, (unsigned long)ep->ContextRecord->Edi, ep->ExceptionRecord->NumberParameters > 1 ? (unsigned long)ep->ExceptionRecord->ExceptionInformation[1] : 0, g_armed, g_host_esp);
    if (!g_armed) return EXCEPTION_CONTINUE_SEARCH;
    g_armed = 0;
    g_fault_code = ep->ExceptionRecord->ExceptionCode;
    ep->ContextRecord->Esp = g_host_esp ? g_host_esp : g_safe_esp;
    ep->ContextRecord->Eip = (DWORD)(uintptr_t)fault_jump;
    ep->ContextRecord->EFlags &= ~0x400u;   /* the faulting code may have set the direction flag (memmove does) */
    return EXCEPTION_CONTINUE_EXECUTION;
}

/* watchdog: a trial that runs over a second (random input made a loop endless) is abandoned
   the same way as a fault */
static volatile DWORD g_trial_start;
static HANDLE g_main_thread;
static DWORD WINAPI watchdog(LPVOID p)
{
    (void)p;
    for (;;) {
        Sleep(100);
        if (!g_armed || GetTickCount() - g_trial_start < 1000) continue;
        SuspendThread(g_main_thread);
        if (g_armed) {
            CONTEXT ctx; ctx.ContextFlags = CONTEXT_CONTROL;
            GetThreadContext(g_main_thread, &ctx);
            g_armed = 0;
            g_fault_code = 0xE0000002;   /* timeout */
            if (getenv("GWG_DUMP")) printf("    [watchdog: %s ran over 1 s at eip=%08lX]\n", g_host_esp ? "original" : "translated", (unsigned long)ctx.Eip);
            ctx.Esp = g_host_esp ? g_host_esp : g_safe_esp;
            ctx.Eip = (DWORD)(uintptr_t)fault_jump;
            ctx.EFlags &= ~0x400u;
            SetThreadContext(g_main_thread, &ctx);
        }
        ResumeThread(g_main_thread);
    }
    return 0;
}

/* translated code calls abort() for int3 / divide by zero: make that a fault too */
static void abort_handler(int sig) { (void)sig; RaiseException(0xE0000001, 0, 0, NULL); }

/* ---------------------------------------------------------------- game.exe mapping */
static int map_game(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    u8 *d = malloc(n);
    if (fread(d, 1, n, f) != (size_t)n) return 0;
    fclose(f);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(d + ((IMAGE_DOS_HEADER *)d)->e_lfanew);
    u32 base = nt->OptionalHeader.ImageBase, size = nt->OptionalHeader.SizeOfImage;
    /* the parent reserved this range before we started (see main); commit it now */
    u8 *m = VirtualAlloc((void *)(uintptr_t)base, size, MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (m != (u8 *)(uintptr_t)base) {
        MEMORY_BASIC_INFORMATION mi;
        printf("cannot map game.exe at %08X (size %X, error %lu)\n", base, size, GetLastError());
        for (u32 a = base; a < base + size; a = (u32)(uintptr_t)mi.BaseAddress + (u32)mi.RegionSize) {
            if (!VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi)) break;
            if (mi.State != MEM_FREE) printf("  in use: %08X +%lX state %lX type %lX\n", (u32)(uintptr_t)mi.BaseAddress, (unsigned long)mi.RegionSize, mi.State, mi.Type);
        }
        return 0;
    }
    memcpy(m, d, nt->OptionalHeader.SizeOfHeaders);
    IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(nt);
    u32 dlo = 0xffffffff, dhi = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        memcpy(m + s[i].VirtualAddress, d + s[i].PointerToRawData,
               s[i].SizeOfRawData < s[i].Misc.VirtualSize || !s[i].Misc.VirtualSize ? s[i].SizeOfRawData : s[i].Misc.VirtualSize);
        if (s[i].Characteristics & IMAGE_SCN_MEM_WRITE) {
            if (s[i].VirtualAddress < dlo) dlo = s[i].VirtualAddress;
            if (s[i].VirtualAddress + s[i].Misc.VirtualSize > dhi) dhi = s[i].VirtualAddress + s[i].Misc.VirtualSize;
        }
    }
    g_data = m + dlo; g_data_size = dhi - dlo;
    free(d);
    return 1;
}

/* ---------------------------------------------------------------- random state */
static u32 rng = 12345;
static u32 rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

static int g_safe_inputs;   /* functions that can reach rep movs/stos: only small ints and in-bounds pointers */
static u32 rnd_safe(void);
static u32 rnd_value(void)
{
    if (g_safe_inputs) return rnd_safe();
    switch (rnd() % 4) {
    case 0: return rnd() % 64;                                                     /* small int */
    case 1: { float f = (float)((s32)(rnd() % 2000) - 1000) / 16.0f; return f2u(f); } /* plain float */
    default: return (u32)(uintptr_t)(g_scratch + SCRATCH_SIZE / 4 + (rnd() % (SCRATCH_SIZE / 2) & ~3u)); /* pointer */
    }
}

static u32 rnd_safe(void)
{
    return rnd() % 2 ? rnd() % 64 : (u32)(uintptr_t)(g_scratch + SCRATCH_SIZE / 4 + (rnd() % (SCRATCH_SIZE / 4) & ~3u));
}

static double rnd_fp(void)
{
    switch (rnd() % 8) {
    case 0: case 1: case 2: return ((double)((s32)(rnd() % 2000) - 1000)) / 8.0;
    case 3: { u32 lo = rnd_value() & 0x7fffffffu; u32 hi = rnd() & 0x80000000u; return (double)u2f(lo | hi); }   /* any float, incl. huge/tiny; the order is explicit so other compilers draw the same numbers */
    case 4: return (double)((s32)rnd());
    case 5: return (double)((s32)(rnd() % 100000) - 50000) * 0.37;
    case 6: { static const double p[] = { 0.0, -0.0, 0.5, -0.5, 1.0, -1.0, 2.0, 255.0, 256.0, 65535.0, 3.5, 1e10, -1e10 }; return p[rnd() % 13]; }
    default: return (double)((s32)(rnd() % 20000) - 10000) / 1000.0;
    }
}

static void make_state(cpu_t *c)
{
    for (u32 i = 0; i < SCRATCH_SIZE; i += 4) { u32 v = rnd_value(); memcpy(g_scratch + i, &v, 4); }
    for (u32 i = 0; i < STACK_SIZE; i += 4) { u32 v = rnd_value(); memcpy(g_stack + i, &v, 4); }
    u32 *r = &c->eax;
    for (int i = 0; i < 8; i++) r[i] = rnd_value();
    c->esp = (u32)(uintptr_t)(g_stack + STACK_SIZE / 2);
    for (int i = 0; i < 8; i++) for (int k = 0; k < 4; k++) c->xmm[i].u[k] = rnd() % 3 ? f2u((float)((s32)(rnd() % 2000) - 1000) / 8.0f) : rnd_value();
    memset(c->fp, 0, sizeof c->fp); c->top = 0; c->fsw = 0; c->fcw = 0x27F;
    u32 nfp = rnd() % 3;                                   /* functions taking a float on the x87 stack get one */
    c->top = (8 - nfp) & 7;
    for (u32 k = 0; k < nfp; k++) c->fp[(c->top + k) & 7] = rnd_fp();
    u32 ret = (u32)(uintptr_t)native_return;
    memcpy(g_stack + STACK_SIZE / 2, &ret, 4);
}

static u32 g_snap_seh;     /* NT_TIB.ExceptionList: the C++ EH prolog (0x5648C8) rewrites fs:[0] */
static void snapshot(void)
{
    g_snap_seh = *(u32 *)(uintptr_t)g_fs_base;
    memcpy(g_snap_scratch, g_scratch, SCRATCH_SIZE);
    memcpy(g_snap_stack, g_stack, STACK_SIZE);
    memcpy(g_snap_data, g_data, g_data_size);
}
static void restore(void)
{
    *(u32 *)(uintptr_t)g_fs_base = g_snap_seh;
    memcpy(g_scratch, g_snap_scratch, SCRATCH_SIZE);
    memcpy(g_stack, g_snap_stack, STACK_SIZE);
    memcpy(g_data, g_snap_data, g_data_size);
}

/* ---------------------------------------------------------------- one trial */
enum { T_PASS, T_FAIL, T_SKIP };

static int g_nat_fpmask;
/* turn the fnsave image into the same representation the translated code uses (double per physical register) */
static void decode_fpu(cpu_t *c)
{
    u32 sw = g_fpimg[4] | (g_fpimg[5] << 8), tw = g_fpimg[8] | (g_fpimg[9] << 8);
    c->fcw = g_fpimg[0] | (g_fpimg[1] << 8); c->fsw = sw; c->top = (sw >> 11) & 7;
    g_nat_fpmask = 0;
    for (int i = 0; i < 8; i++) {
        int r = (c->top + i) & 7;
        if (((tw >> (2 * r)) & 3) != 3) { g_nat_fpmask |= 1 << r; c->fp[r] = ld80((u32)(uintptr_t)(g_fpimg + 28 + 10 * i)); }
        else c->fp[r] = 0;
    }
}

static int fpu_mismatch(const cpu_t *n, const cpu_t *t, char *why)
{
    if (n->top != t->top) { sprintf(why, "x87 TOP: native %u, translated %u", n->top, t->top); return 1; }
    if ((n->fcw & 0x0F3F) != (t->fcw & 0x0F3F)) { sprintf(why, "x87 control word: native %04X, translated %04X", n->fcw, t->fcw); return 1; }
    int tm = 0;
    for (u32 k = 0; k < ((8 - t->top) & 7); k++) tm |= 1 << ((t->top + k) & 7);
    if (g_nat_fpmask != tm) { sprintf(why, "x87 stack contents: native regs %02X, translated %02X", g_nat_fpmask, tm); return 1; }
    for (int r = 0; r < 8; r++) {
        if (!(tm >> r & 1)) continue;
        double a = n->fp[r], b = t->fp[r];
        if (a != b && !(a != a && b != b)) {
            u64 ua, ub; memcpy(&ua, &a, 8); memcpy(&ub, &b, 8);
            sprintf(why, "x87 register %d: native %.17g (%016llX), translated %.17g (%016llX)", r, a, (unsigned long long)ua, b, (unsigned long long)ub);
            return 1;
        }
    }
    return 0;
}

static int diff_mem(const char *what, const u8 *a, const u8 *b, u32 n, u32 base, char *why)
{
    for (u32 i = 0; i < n; i++)
        if (a[i] != b[i]) { sprintf(why, "%s byte at %08X: native %02X, translated %02X", what, base + i, a[i], b[i]); return 1; }
    return 0;
}

static u8 *g_nat_scratch, *g_nat_stack, *g_nat_data;

#ifdef GWG_TRACE
/* Re-run a failed trial under single-step on both sides and print where they first disagree. */
static void trace_compare(u32 addr, void (*fn)(cpu_t *), const cpu_t *in)
{
    if (!g_tn) { g_tn = malloc(MAXT * sizeof(tent)); g_tt = malloc(MAXT * sizeof(tent)); }
    cpu_t nat = *in, tr = *in;
    restore();
    g_ntn = 0; g_stepping = 1; g_tf = 1;
    g_ctx = &nat; g_fn = addr; g_host_esp = 0;
    if (__builtin_setjmp(g_jb)) { g_tf = 0; g_stepping = 0; restore(); printf("    trace: original faulted during stepping\n"); return; }
    g_armed = 1; run_native_asm(); g_armed = 0; g_tf = 0; g_stepping = 0;
    restore();
    g_ntt = 0; g_tr_on = 1; g_host_esp = 0;
    if (__builtin_setjmp(g_jb)) { g_tr_on = 0; restore(); printf("    trace: translated code faulted at the instruction at %08X (step %d); its registers there: eax=%08X ecx=%08X edx=%08X esp=%08X\n", g_ntt ? g_tt[g_ntt - 1].eip : 0, g_ntt, g_tt[g_ntt-1].r[0], g_tt[g_ntt-1].r[1], g_tt[g_ntt-1].r[2], g_tt[g_ntt-1].r[4]); goto cmp; }
    g_armed = 1; fn(&tr); g_armed = 0; g_tr_on = 0;
    restore();
cmp:;
    static const char *const RN[8] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi" };
    int n = g_ntn < g_ntt ? g_ntn : g_ntt;
    printf("    trace: original executed %d instructions, translated %d\n", g_ntn, g_ntt);
    for (int i = 0; i < n; i++) {
        int bad = g_tn[i].eip != g_tt[i].eip;
        for (int r = 0; r < 8 && !bad; r++) bad = (g_tn[i].r[r] & (r ? ~0u : ~0x82FFu)) != (g_tt[i].r[r] & (r ? ~0u : ~0x82FFu));
        if (!bad) continue;
        printf("    first divergence at step %d (before the instruction at %08X in the original, %08X translated)\n", i, g_tn[i].eip, g_tt[i].eip);
        for (int k = i > 3 ? i - 3 : 0; k <= i; k++) printf("      %s step %d: %08X\n", k == i ? ">>" : "  ", k, g_tn[k].eip);
        if (g_tn[i].eip != g_tt[i].eip) printf("      control flow differs\n");
        for (int r = 0; r < 8; r++) if (g_tn[i].r[r] != g_tt[i].r[r]) printf("      %s: native %08X, translated %08X\n", RN[r], g_tn[i].r[r], g_tt[i].r[r]);
        printf("      (the instruction at step %d is the one that went wrong; see 'objdump -d' for %08X)\n", i - 1, i ? g_tn[i - 1].eip : 0);
        return;
    }
    printf("    trace: no register divergence in %d steps\n", n);
}
#endif

/* ---------------------------------------------------------------- test vectors for the PowerPC backend
   With GWG_VEC=file, every trial that passes (native == C translation) appends a record: the RNG state that rebuilds
   its inputs, and what the original code left behind (registers, and FNV hashes of the stack, heap and game data).
   The 360 engine rebuilds the same inputs, runs the PowerPC translation and compares. Fields are big-endian u32. */
static FILE *g_vec;
/* A record is collected whole and written in one go, so a crash of the test process never leaves half a record behind. */
static u8 g_vrec[72]; static int g_vn;
static void vw(u32 v)
{
    g_vrec[g_vn++] = (u8)(v >> 24); g_vrec[g_vn++] = (u8)(v >> 16); g_vrec[g_vn++] = (u8)(v >> 8); g_vrec[g_vn++] = (u8)v;
    if (g_vn == 72) { fwrite(g_vrec, 1, 72, g_vec); fflush(g_vec); g_vn = 0; }
}
static u32 fnv(const u8 *p, u32 n) { u32 h = 2166136261u; for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; } return h; }
static void vec_header(void)
{
    vw(1); vw((u32)(uintptr_t)g_scratch); vw(SCRATCH_SIZE); vw((u32)(uintptr_t)g_stack); vw(STACK_SIZE);
    vw((u32)(uintptr_t)g_data); vw(g_data_size); vw(0); vw(0); vw(0); vw(0); vw(0); vw(0); vw(0); vw(0); vw(0); vw(0); vw(0);
}
static void vec_record(u32 addr, u32 rng_before, int unsafe, const cpu_t *nat)
{
    /* 0x530C31 indexes an array by an unchecked quotient, so it reads memory outside the regions the engine can rebuild
       (here: other data of the harness process); its result cannot be reproduced from the seed. */
    if (addr == 0x530C31) return;
    /* 0x529776 returns the host thread's SEH chain head (fs:[0]), a stack address of the test process */
    if (addr == 0x529776) return;
    /* these read or push host-thread values (fs:[0] via the SEH prolog 0x52A1F8, fs:[0x18]) or call 0x530C31 */
    if (addr == 0x52ACB3 || addr == 0x530CB0 || addr == 0x5312DD || addr == 0x544408 || addr == 0x5648C8 ||
        addr == 0x5648E7 || addr == 0x564945 || addr == 0x5649A5 || addr == 0x564ADC || addr == 0x565036) return;
    vw(2); vw(addr); vw(rng_before); vw(unsafe); vw((u32)(uintptr_t)native_return);
    const u32 *r = &nat->eax; for (int i = 0; i < 8; i++) vw(r[i]);
    vw(fnv(g_nat_stack, STACK_SIZE)); vw(fnv(g_nat_scratch, SCRATCH_SIZE)); vw(fnv(g_nat_data, g_data_size));
    /* xmm registers: 8 x 4 lanes, each as 4 little-endian bytes */
    u8 xb[128]; for (int i = 0; i < 8; i++) for (int k = 0; k < 4; k++) memcpy(xb + i * 16 + k * 4, &nat->xmm[i].u[k], 4);
    vw(fnv(xb, sizeof xb));
    /* x87: TOP, control word (masked), which registers hold values, then each one's bits (any NaN counts as one) */
    u8 fb[12 + 64]; u32 nb = 0;
    #define PUT(v) do { u32 _v = (v); fb[nb++] = (u8)(_v >> 24); fb[nb++] = (u8)(_v >> 16); fb[nb++] = (u8)(_v >> 8); fb[nb++] = (u8)_v; } while (0)
    PUT(nat->top); PUT(nat->fcw & 0x0F3F); PUT((u32)g_nat_fpmask);
    for (int r = 0; r < 8; r++) if (g_nat_fpmask >> r & 1) {
        double d = nat->fp[r]; u64 b; if (d != d) b = 0x7FF8000000000000ull; else memcpy(&b, &d, 8);
        PUT((u32)(b >> 32)); PUT((u32)b);
    }
    vw(fnv(fb, nb));
}

static int trial(u32 addr, void (*fn)(cpu_t *), char *why, int unsafe, int fsw, int approx)
{
    g_safe_inputs = unsafe;
    cpu_t in, nat, tr;
    g_safe_esp = ((u32)(uintptr_t)__builtin_frame_address(0) - 1024) & ~15u;
    u32 rng_before = rng;
    make_state(&in);
    g_fs_base = (u32)(uintptr_t)NtCurrentTeb();
    snapshot();
    if (getenv("GWG_DUMP")) printf("    in: eax=%08X ecx=%08X edx=%08X ebx=%08X esp=%08X ebp=%08X esi=%08X edi=%08X scratch=%p stack=%p\n", in.eax, in.ecx, in.edx, in.ebx, in.esp, in.ebp, in.esi, in.edi, (void *)g_scratch, (void *)g_stack);
    if (getenv("GWG_DUMP")) { printf("    stack args:"); for (int k = 0; k < 8; k++) { u32 v; memcpy(&v, g_stack + (in.esp - (u32)(uintptr_t)g_stack) + 4 * k, 4); printf(" %08X", v); } printf("  fp in: n=%u %g %g\n", (8 - in.top) & 7, in.fp[in.top & 7], in.fp[(in.top + 1) & 7]); }

    g_fpin_n = (8 - in.top) & 7;
    g_fpin[0] = in.fp[in.top & 7]; g_fpin[1] = in.fp[(in.top + 1) & 7];

    /* native */
    nat = in;
    g_ctx = &nat; g_fn = addr; g_host_esp = 0;
    if (__builtin_setjmp(g_jb)) { restore(); return T_SKIP; }       /* original code faulted: input not meaningful */
    if (getenv("GWG_DUMP")) puts("    [starting native]");
    g_trial_start = GetTickCount(); g_armed = 1;
    run_native_asm();
    g_armed = 0;
    if (getenv("GWG_DUMP")) puts("    [native finished]");
    decode_fpu(&nat);
    if (nat.fsw & 0x40) { restore(); return T_SKIP; }      /* x87 stack fault: the original used a float argument that was not there */
    memcpy(g_nat_scratch, g_scratch, SCRATCH_SIZE);
    memcpy(g_nat_stack, g_stack, STACK_SIZE);
    memcpy(g_nat_data, g_data, g_data_size);

    /* translated */
    restore();
    tr = in;
    g_host_esp = 0;
    g_hit_external = 0;
    if (__builtin_setjmp(g_jb)) {
        if (g_hit_external) { restore(); return T_SKIP; }     /* indirect call into random data: the original ran garbage, nothing to compare */
        sprintf(why, "translated code faulted (%08lX), original did not", (unsigned long)g_fault_code);
        restore();
#ifdef GWG_TRACE
        trace_compare(addr, fn, &in);
#endif
        return T_FAIL;
    }
    g_trial_start = GetTickCount(); g_armed = 1;
    fn(&tr);
    g_armed = 0;
    if (getenv("GWG_DUMP")) puts("    [translated finished]");

    static const char *const RN[8] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi" };
    u32 *a = &nat.eax, *b = &tr.eax;
    int bad = 0;
    if (approx) {      /* x87 sin/cos/log/atan differ from libm in the last bits: compare only state that must not depend on that */
        static const int KEEP[] = { 3, 4, 5, 6, 7 };    /* ebx esp ebp esi edi */
        for (int k = 0; k < 5 && !bad; k++) if (a[KEEP[k]] != b[KEEP[k]]) { sprintf(why, "register %d: native %08X, translated %08X", KEEP[k], a[KEEP[k]], b[KEEP[k]]); bad = 1; }
        if (!bad && nat.top != tr.top) { sprintf(why, "x87 TOP: native %u, translated %u", nat.top, tr.top); bad = 1; }
        restore();
        return bad ? T_FAIL : T_PASS;
    }
    if (fsw) { nat.eax &= ~0x82FFu; tr.eax &= ~0x82FFu; }   /* fnstsw also reports sticky exception bits, which the model does not track */
    for (int i = 0; i < 8 && !bad; i++)
        if (a[i] != b[i]) { sprintf(why, "%s: native %08X, translated %08X", RN[i], a[i], b[i]); bad = 1; }
    for (int i = 0; i < 8 && !bad; i++)
        for (int k = 0; k < 4 && !bad; k++)
            if (nat.xmm[i].u[k] != tr.xmm[i].u[k]) {
                sprintf(why, "xmm%d[%d]: native %08X, translated %08X", i, k, nat.xmm[i].u[k], tr.xmm[i].u[k]); bad = 1;
            }
    if (!bad) bad = fpu_mismatch(&nat, &tr, why);
    if (!bad) bad = diff_mem("stack", g_nat_stack, g_stack, STACK_SIZE, (u32)(uintptr_t)g_stack, why);
    if (bad && getenv("GWG_DUMP")) {
        printf("    %s\n    in eax=%08X ecx=%08X edx=%08X ebx=%08X ebp=%08X esi=%08X edi=%08X esp=%08X\n", why, in.eax, in.ecx, in.edx, in.ebx, in.ebp, in.esi, in.edi, in.esp);
        u32 lo = in.esp - 0xE0, hi = in.esp + 0x20;
        for (u32 a = lo; a < hi; a += 4) {
            u32 n, t, o; memcpy(&n, g_nat_stack + (a - (u32)(uintptr_t)g_stack), 4); memcpy(&t, g_stack + (a - (u32)(uintptr_t)g_stack), 4); memcpy(&o, g_snap_stack + (a - (u32)(uintptr_t)g_stack), 4);
            printf("    [esp%+4d] initial %08X native %08X translated %08X%s\n", (int)(a - in.esp), o, n, t, n != t ? "  <--" : "");
        }
    }
    if (!bad) bad = diff_mem("heap", g_nat_scratch, g_scratch, SCRATCH_SIZE, (u32)(uintptr_t)g_scratch, why);
    if (!bad) bad = diff_mem("game data", g_nat_data, g_data, g_data_size, (u32)(uintptr_t)g_data, why);
    restore();
#ifdef GWG_TRACE
    if (bad) trace_compare(addr, fn, &in);
#endif
    if (bad) {
        /* run the original again from the same state: if it now gives a different answer, the input made it read
           memory the harness does not control (its own heap, say), so the trial proves nothing */
        cpu_t again = in;
        g_ctx = &again; g_fn = addr; g_host_esp = 0;
        if (__builtin_setjmp(g_jb)) { restore(); return T_SKIP; }
        g_trial_start = GetTickCount(); g_armed = 1;
        run_native_asm();
        g_armed = 0;
        restore();
        if (memcmp(&again.eax, &nat.eax, 8 * sizeof(u32)) || memcmp(again.xmm, nat.xmm, sizeof nat.xmm)) return T_SKIP;
    }
    if (!bad && g_vec) vec_record(addr, rng_before, unsafe, &nat);
    return bad ? T_FAIL : T_PASS;
}

/* Windows maps its own files low in the address space while a process starts, often right on
   0x400000. So the harness relaunches itself suspended, reserves game.exe's range in the child
   before any of that happens, then lets it run with "--child". */
#define GAME_BASE 0x400000u
#define GAME_SIZE 0x1C8000u
/* The tests run in a child process. Random inputs can wreck the child beyond recovery (the original recursing off the end of
   its stack, say): the parent notes which function the child was on, counts it as untestable and starts a new child after it. */
static int relaunch(void)
{
    char cmd[4096], idx[32];
    int start = 0, crashes = 0;
    for (;;) {
        snprintf(cmd, sizeof cmd, "%s --child", GetCommandLineA());
        snprintf(idx, sizeof idx, "%d", start);
        SetEnvironmentVariableA("GWG_START_INDEX", idx);
        DeleteFileA("harness.progress");
        if (start == 0) DeleteFileA("harness.results");
        STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi;
        if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_SUSPENDED, NULL, NULL, &si, &pi)) {
            printf("CreateProcess failed (%lu)\n", GetLastError()); return 1;
        }
        if (!VirtualAllocEx(pi.hProcess, (void *)(uintptr_t)GAME_BASE, GAME_SIZE, MEM_RESERVE, PAGE_EXECUTE_READWRITE))
            printf("warning: could not reserve %08X in child (%lu)\n", GAME_BASE, GetLastError());
        ResumeThread(pi.hThread);
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        if (code == 0 || code == 2) {
            long fp = 0, ff = 0, fn = 0, tp = 0, tf = 0, ts = 0; int p, fl, s;
            FILE *rf = fopen("harness.results", "r");
            if (rf) { while (fscanf(rf, "%d %d %d", &p, &fl, &s) == 3) { tp += p; tf += fl; ts += s; if (fl) ff++; else if (p) fp++; else fn++; } fclose(rf); }
            printf("\nTOTAL: %ld functions passed every trial, %ld failed, %ld untestable (original faulted on every input), %d crashed the test process\n", fp, ff, fn, crashes);
            printf("TOTAL trials: %ld passed, %ld failed, %ld skipped\n", tp, tf, ts);
            return ff ? 2 : 0;
        }
        int last = -1; unsigned lastaddr = 0; FILE *f = fopen("harness.progress", "r");
        if (f) { if (fscanf(f, "%d %x", &last, &lastaddr) < 1) last = -1; fclose(f); }
        if (last < start) { printf("child died (exit %08lX) before testing anything\n", (unsigned long)code); return 1; }
        printf("CRASH: test process died (exit %08lX) on function %08X (index %d); counted as untestable\n", (unsigned long)code, lastaddr, last);
        crashes++; start = last + 1;
    }
}
static int g_argc; static char **g_argv;
static int test_main(int argc, char **argv);
static DWORD WINAPI worker(LPVOID p) { (void)p; return (DWORD)test_main(g_argc, g_argv); }

int main(int argc, char **argv)
{
    if (argc < 2) { printf("usage: harness game.exe [trials]\n"); return 1; }
    if (strcmp(argv[argc - 1], "--child")) return relaunch();
    argc--;
    /* deep call chains on random data can recurse far: run the tests on a thread with a big stack */
    g_argc = argc; g_argv = argv;
    HANDLE th = CreateThread(NULL, 16 * 1024 * 1024, worker, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    WaitForSingleObject(th, INFINITE);
    DWORD code = 1; GetExitCodeThread(th, &code);
    return (int)code;
}

static int test_main(int argc, char **argv)
{
    int trials = argc > 2 ? atoi(argv[2]) : 50;
    if (!map_game(argv[1])) return 1;
    g_scratch = VirtualAlloc(NULL, SCRATCH_SIZE, MEM_COMMIT, PAGE_READWRITE);
    g_stack = VirtualAlloc(NULL, STACK_SIZE, MEM_COMMIT, PAGE_READWRITE);
    g_snap_scratch = malloc(SCRATCH_SIZE); g_snap_stack = malloc(STACK_SIZE); g_snap_data = malloc(g_data_size);
    g_nat_scratch = malloc(SCRATCH_SIZE); g_nat_stack = malloc(STACK_SIZE); g_nat_data = malloc(g_data_size);
    setvbuf(stdout, NULL, _IONBF, 0);
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main_thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
    CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
    AddVectoredExceptionHandler(1, on_fault);
    signal(SIGABRT, abort_handler);

    static u32 only_list[8192]; int n_only = 0;
    if (getenv("GWG_ONLY")) { FILE *lf = fopen(getenv("GWG_ONLY"), "r"); unsigned v; while (lf && n_only < 8192 && fscanf(lf, "%x", &v) == 1) only_list[n_only++] = v; if (lf) fclose(lf); }
    if (getenv("GWG_VEC")) { g_vec = fopen(getenv("GWG_VEC"), "ab"); if (g_vec) vec_header(); }
    int n = sizeof GEN / sizeof GEN[0], fpass = 0, ffail = 0, fnone = 0;
    long tp = 0, tf = 0, ts = 0;
    int verbose = argc > 3;
    u32 only = argc > 4 ? (u32)strtoul(argv[4], NULL, 16) : 0;
    int first_index = getenv("GWG_START_INDEX") ? atoi(getenv("GWG_START_INDEX")) : 0;
    for (int i = first_index; i < n; i++) {
        int p = 0, f = 0, s = 0;
        if (only && GEN[i].addr != only) continue;
        if (n_only) { int hit = 0; for (int k = 0; k < n_only; k++) if (only_list[k] == GEN[i].addr) { hit = 1; break; } if (!hit) continue; }
        if (!GEN[i].ninsn) continue;                 /* stub for an MMX/3DNow! path: nothing to compare */
        rng = GEN[i].addr * 2654435761u | 1;   /* each function gets the same inputs whether tested alone or in the full run */
        { FILE *pf = fopen("harness.progress", "w"); if (pf) { fprintf(pf, "%d %08X\n", i, GEN[i].addr); fclose(pf); } }
        if (verbose) printf("testing %08X (index %d)\n", GEN[i].addr, i);
        char why[160] = "", first[160] = "";
        for (int t = 0; t < trials; t++) {
            if (verbose && only) printf("  trial %d (rng %u)\n", t, rng);
            int r = trial(GEN[i].addr, GEN[i].fn, why, GEN[i].unsafe, GEN[i].fsw, GEN[i].approx);
            if (r == T_PASS) p++;
            else if (r == T_SKIP) s++;
            else { if (!f) strcpy(first, why); f++; }
        }
        tp += p; tf += f; ts += s;
        { FILE *rf = fopen("harness.results", "a"); if (rf) { fprintf(rf, "%d %d %d\n", p, f, s); fclose(rf); } }
        if (f) { ffail++; printf("FAIL %08X (%d insns): %d/%d trials differ; first: %s\n", GEN[i].addr, GEN[i].ninsn, f, p + f, first); }
        else if (p) fpass++;
        else fnone++;
    }
    if (g_vec) fclose(g_vec);
    printf("\nfunctions: %d passed every trial, %d failed, %d untestable (original faulted on every input)\n", fpass, ffail, fnone);
    printf("trials: %ld passed, %ld failed, %ld skipped\n", tp, tf, ts);
    return ffail ? 2 : 0;
}
