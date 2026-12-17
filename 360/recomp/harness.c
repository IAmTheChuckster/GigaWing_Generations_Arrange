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

/* ---------------------------------------------------------------- native call trampoline */
cpu_t *g_ctx;
u32 g_fn, g_host_esp, g_tmp;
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
    "  cld\n"
    "  jmp *_g_fn\n"
    ".globl _native_return\n"
    "_native_return:\n"
    "  movl %eax, _g_tmp\n"
    "  movl _g_ctx, %eax\n"
    "  movl %ecx, 4(%eax)\n  movl %edx, 8(%eax)\n  movl %ebx, 12(%eax)\n  movl %esp, 16(%eax)\n"
    "  movl %ebp, 20(%eax)\n  movl %esi, 24(%eax)\n  movl %edi, 28(%eax)\n"
    "  movl _g_tmp, %ecx\n  movl %ecx, 0(%eax)\n"
    "  movups %xmm0, 32(%eax)\n  movups %xmm1, 48(%eax)\n  movups %xmm2, 64(%eax)\n  movups %xmm3, 80(%eax)\n"
    "  movups %xmm4, 96(%eax)\n  movups %xmm5, 112(%eax)\n  movups %xmm6, 128(%eax)\n  movups %xmm7, 144(%eax)\n"
    "  movl _g_host_esp, %esp\n"
    "  popl %edi\n  popl %esi\n  popl %ebx\n  popl %ebp\n"
    "  xorl %eax, %eax\n  ret\n");

/* ---------------------------------------------------------------- crash recovery */
static jmp_buf g_jb;
static volatile int g_armed;
static DWORD g_fault_code;

static void fault_jump(void) { longjmp(g_jb, 1); }

static LONG CALLBACK on_fault(EXCEPTION_POINTERS *ep)
{
    if (!g_armed) return EXCEPTION_CONTINUE_SEARCH;
    g_armed = 0;
    g_fault_code = ep->ExceptionRecord->ExceptionCode;
    ep->ContextRecord->Esp = g_host_esp ? g_host_esp : ep->ContextRecord->Esp;
    ep->ContextRecord->Eip = (DWORD)(uintptr_t)fault_jump;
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
            if (g_host_esp) ctx.Esp = g_host_esp;
            ctx.Eip = (DWORD)(uintptr_t)fault_jump;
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

static u32 rnd_value(void)
{
    switch (rnd() % 4) {
    case 0: return rnd() % 64;                                                     /* small int */
    case 1: { float f = (float)((s32)(rnd() % 2000) - 1000) / 16.0f; return f2u(f); } /* plain float */
    default: return (u32)(uintptr_t)(g_scratch + SCRATCH_SIZE / 4 + (rnd() % (SCRATCH_SIZE / 2) & ~3u)); /* pointer */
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
    u32 ret = (u32)(uintptr_t)native_return;
    memcpy(g_stack + STACK_SIZE / 2, &ret, 4);
}

static void snapshot(void)
{
    memcpy(g_snap_scratch, g_scratch, SCRATCH_SIZE);
    memcpy(g_snap_stack, g_stack, STACK_SIZE);
    memcpy(g_snap_data, g_data, g_data_size);
}
static void restore(void)
{
    memcpy(g_scratch, g_snap_scratch, SCRATCH_SIZE);
    memcpy(g_stack, g_snap_stack, STACK_SIZE);
    memcpy(g_data, g_snap_data, g_data_size);
}

/* ---------------------------------------------------------------- one trial */
enum { T_PASS, T_FAIL, T_SKIP };

static int diff_mem(const char *what, const u8 *a, const u8 *b, u32 n, u32 base, char *why)
{
    for (u32 i = 0; i < n; i++)
        if (a[i] != b[i]) { sprintf(why, "%s byte at %08X: native %02X, translated %02X", what, base + i, a[i], b[i]); return 1; }
    return 0;
}

static u8 *g_nat_scratch, *g_nat_stack, *g_nat_data;

static int trial(u32 addr, void (*fn)(cpu_t *), char *why)
{
    cpu_t in, nat, tr;
    make_state(&in);
    snapshot();

    /* native */
    nat = in;
    g_ctx = &nat; g_fn = addr; g_host_esp = 0;
    if (setjmp(g_jb)) { restore(); return T_SKIP; }       /* original code faulted: input not meaningful */
    g_trial_start = GetTickCount(); g_armed = 1;
    run_native_asm();
    g_armed = 0;
    memcpy(g_nat_scratch, g_scratch, SCRATCH_SIZE);
    memcpy(g_nat_stack, g_stack, STACK_SIZE);
    memcpy(g_nat_data, g_data, g_data_size);

    /* translated */
    restore();
    tr = in;
    g_host_esp = 0;
    if (setjmp(g_jb)) { sprintf(why, "translated code faulted (%08lX), original did not", (unsigned long)g_fault_code); restore(); return T_FAIL; }
    g_trial_start = GetTickCount(); g_armed = 1;
    fn(&tr);
    g_armed = 0;

    static const char *const RN[8] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi" };
    u32 *a = &nat.eax, *b = &tr.eax;
    int bad = 0;
    for (int i = 0; i < 8 && !bad; i++)
        if (a[i] != b[i]) { sprintf(why, "%s: native %08X, translated %08X", RN[i], a[i], b[i]); bad = 1; }
    for (int i = 0; i < 8 && !bad; i++)
        for (int k = 0; k < 4 && !bad; k++)
            if (nat.xmm[i].u[k] != tr.xmm[i].u[k]) {
                sprintf(why, "xmm%d[%d]: native %08X, translated %08X", i, k, nat.xmm[i].u[k], tr.xmm[i].u[k]); bad = 1;
            }
    if (!bad) bad = diff_mem("stack", g_nat_stack, g_stack, STACK_SIZE, (u32)(uintptr_t)g_stack, why);
    if (!bad) bad = diff_mem("heap", g_nat_scratch, g_scratch, SCRATCH_SIZE, (u32)(uintptr_t)g_scratch, why);
    if (!bad) bad = diff_mem("game data", g_nat_data, g_data, g_data_size, (u32)(uintptr_t)g_data, why);
    restore();
    return bad ? T_FAIL : T_PASS;
}

/* Windows maps its own files low in the address space while a process starts, often right on
   0x400000. So the harness relaunches itself suspended, reserves game.exe's range in the child
   before any of that happens, then lets it run with "--child". */
#define GAME_BASE 0x400000u
#define GAME_SIZE 0x1C8000u
static int relaunch(void)
{
    char cmd[4096];
    snprintf(cmd, sizeof cmd, "%s --child", GetCommandLineA());
    STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi;
    if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_SUSPENDED, NULL, NULL, &si, &pi)) {
        printf("CreateProcess failed (%lu)\n", GetLastError()); return 1;
    }
    if (!VirtualAllocEx(pi.hProcess, (void *)(uintptr_t)GAME_BASE, GAME_SIZE, MEM_RESERVE, PAGE_EXECUTE_READWRITE))
        printf("warning: could not reserve %08X in child (%lu)\n", GAME_BASE, GetLastError());
    ResumeThread(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    return (int)code;
}

int main(int argc, char **argv)
{
    if (argc < 2) { printf("usage: harness game.exe [trials]\n"); return 1; }
    if (strcmp(argv[argc - 1], "--child")) return relaunch();
    argc--;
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

    int n = sizeof GEN / sizeof GEN[0], fpass = 0, ffail = 0, fnone = 0;
    long tp = 0, tf = 0, ts = 0;
    for (int i = 0; i < n; i++) {
        int p = 0, f = 0, s = 0;
        char why[160] = "", first[160] = "";
        for (int t = 0; t < trials; t++) {
            int r = trial(GEN[i].addr, GEN[i].fn, why);
            if (r == T_PASS) p++;
            else if (r == T_SKIP) s++;
            else { if (!f) strcpy(first, why); f++; }
        }
        tp += p; tf += f; ts += s;
        if (f) { ffail++; printf("FAIL %08X (%d insns): %d/%d trials differ; first: %s\n", GEN[i].addr, GEN[i].ninsn, f, p + f, first); }
        else if (p) fpass++;
        else fnone++;
    }
    printf("\nfunctions: %d passed every trial, %d failed, %d untestable (original faulted on every input)\n", fpass, ffail, fnone);
    printf("trials: %ld passed, %ld failed, %ld skipped\n", tp, tf, ts);
    return ffail ? 2 : 0;
}
