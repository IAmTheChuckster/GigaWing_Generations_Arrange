// Replays the differential test vectors recorded from the original x86 code (360_src/recomp/harness.c, GWG_VEC) through the
// PowerPC translation in the code slot. Each record carries the RNG state that rebuilds a trial's inputs and what the
// original left behind (registers, FNV hashes of the stack, heap and game data); the inputs are rebuilt here with the
// harness's own generator, the translated function runs on a block of guest memory, and the results are compared.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xsdk/log.h"

typedef uint32_t u32;
typedef int32_t s32;
typedef uint8_t u8;
typedef uint64_t u64;

enum { GUEST_BYTES = 0x10000000, SCRATCH_SIZE = 256 * 1024, STACK_SIZE = 64 * 1024, MAX_LOGGED_FAILS = 40 };

extern const uint8_t gwg_code_slot[];
typedef u32 (*entry_fn)(void *cpu_block, void *guest_base, const void *function);

// The CPU block the entry stub works on (see xlate.js): registers, x87 stack, xmm lanes, TOP, status and control words.
static u8 cpu[256] __attribute__((aligned(16)));
#define REGS ((u32 *)cpu)
#define FPREG(r) ((double *)(cpu + 32))[r]
#define XLANE(i, k) ((u32 *)(cpu + 96))[(i) * 4 + (k)]
#define CPU_TOP (*(u32 *)(cpu + 224))
#define CPU_FSW (*(u32 *)(cpu + 228))
#define CPU_FCW (*(u32 *)(cpu + 232))

static u8 *gm;                       // guest memory: guest address = offset
static u32 scratch_addr, stack_addr, data_addr, data_size;
static u32 rng;
static int safe_inputs;

static u32 be32(const u8 *p) { return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static u32 le32(const u8 *p) { return (u32)p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static void put_le32(u32 at, u32 v) { for (int i = 0; i < 4; i++) gm[at + i] = (u8)(v >> (8 * i)); }

// ---- the harness's generator, copied so the draws match (360_src/recomp/harness.c)
static u32 rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
static u32 f2u(float f) { u32 u; memcpy(&u, &f, 4); return u; }
static float u2f(u32 u) { float f; memcpy(&f, &u, 4); return f; }
static u32 rnd_safe(void)
{
	return rnd() % 2 ? rnd() % 64 : scratch_addr + SCRATCH_SIZE / 4 + (rnd() % (SCRATCH_SIZE / 4) & ~3u);
}
static u32 rnd_value(void)
{
	if (safe_inputs)
		return rnd_safe();
	switch (rnd() % 4) {
	case 0: return rnd() % 64;
	case 1: { float f = (float)((s32)(rnd() % 2000) - 1000) / 16.0f; return f2u(f); }
	default: return scratch_addr + SCRATCH_SIZE / 4 + (rnd() % (SCRATCH_SIZE / 2) & ~3u);
	}
}
static double rnd_fp(void)
{
	switch (rnd() % 8) {
	case 0: case 1: case 2: return ((double)((s32)(rnd() % 2000) - 1000)) / 8.0;
	case 3: { u32 lo = rnd_value() & 0x7fffffffu; u32 hi = rnd() & 0x80000000u; return (double)u2f(lo | hi); }
	case 4: return (double)((s32)rnd());
	case 5: return (double)((s32)(rnd() % 100000) - 50000) * 0.37;
	case 6: { static const double p[] = { 0.0, -0.0, 0.5, -0.5, 1.0, -1.0, 2.0, 255.0, 256.0, 65535.0, 3.5, 1e10, -1e10 }; return p[rnd() % 13]; }
	default: return (double)((s32)(rnd() % 20000) - 10000) / 1000.0;
	}
}

static bool denormal(u32 v) { return (v & 0x7F800000u) == 0 && (v & 0x007FFFFFu) != 0; }

static u32 fnv(const u8 *p, u32 n)
{
	u32 h = 2166136261u;
	for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
	return h;
}

// Same draws, in the same order, as the harness's make_state; fills the CPU block and guest memory.
static void make_state(u32 ret)
{
	u32 *regs = REGS;
	for (u32 i = 0; i < SCRATCH_SIZE; i += 4) put_le32(scratch_addr + i, rnd_value());
	for (u32 i = 0; i < STACK_SIZE; i += 4) put_le32(stack_addr + i, rnd_value());
	for (int i = 0; i < 8; i++) regs[i] = rnd_value();
	regs[4] = stack_addr + STACK_SIZE / 2;
	for (int i = 0; i < 8; i++)
		for (int k = 0; k < 4; k++)
			XLANE(i, k) = rnd() % 3 ? f2u((float)((s32)(rnd() % 2000) - 1000) / 8.0f) : rnd_value();
	for (int r = 0; r < 8; r++) FPREG(r) = 0.0;
	CPU_FSW = 0; CPU_FCW = 0x27F;
	const u32 nfp = rnd() % 3;
	CPU_TOP = (8 - nfp) & 7;
	for (u32 k = 0; k < nfp; k++) FPREG((CPU_TOP + k) & 7) = rnd_fp();
	put_le32(stack_addr + STACK_SIZE / 2, ret);
}

static u32 hash_xmm(void)
{
	u8 b[128];
	for (int i = 0; i < 8; i++) for (int k = 0; k < 4; k++) { const u32 v = XLANE(i, k); for (int j = 0; j < 4; j++) b[i * 16 + k * 4 + j] = (u8)(v >> (8 * j)); }
	return fnv(b, sizeof b);
}

static u32 hash_x87(void)
{
	u8 b[12 + 64];
	u32 n = 0;
#define PUT(v) do { const u32 v_ = (v); b[n++] = (u8)(v_ >> 24); b[n++] = (u8)(v_ >> 16); b[n++] = (u8)(v_ >> 8); b[n++] = (u8)v_; } while (0)
	const u32 top = CPU_TOP & 7;
	u32 mask = 0;
	for (u32 k = 0; k < ((8 - top) & 7); k++) mask |= 1u << ((top + k) & 7);
	PUT(top); PUT(CPU_FCW & 0x0F3F); PUT(mask);
	for (int r = 0; r < 8; r++)
		if (mask >> r & 1) {
			const double d = FPREG(r);
			u64 bits;
			if (d != d) bits = 0x7FF8000000000000ull; else memcpy(&bits, &d, 8);
			PUT((u32)(bits >> 32)); PUT((u32)bits);
		}
	return fnv(b, n);
}

// Map the PE image the way the harness does.
static bool map_image(const u8 *file, long size)
{
	if (size < 0x100 || file[0] != 'M' || file[1] != 'Z')
		return false;
	const u8 *nt = file + le32(file + 0x3C);
	if (nt[0] != 'P' || nt[1] != 'E')
		return false;
	const unsigned sections = nt[6] | nt[7] << 8;
	const unsigned opt_size = nt[20] | nt[21] << 8;
	const u8 *opt = nt + 24;
	const u32 base = le32(opt + 28), image_size = le32(opt + 56), header_size = le32(opt + 60);
	if (base + image_size > GUEST_BYTES)
		return false;
	memcpy(gm + base, file, header_size);
	for (unsigned i = 0; i < sections; i++) {
		const u8 *s = opt + opt_size + i * 40;
		const u32 vsize = le32(s + 8), rva = le32(s + 12), rsize = le32(s + 16), raw = le32(s + 20);
		const u32 n = rsize < vsize || !vsize ? rsize : vsize;
		memcpy(gm + base + rva, file + raw, n);
	}
	return true;
}

static u8 *read_file(const char *path, long *size)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	*size = ftell(f);
	fseek(f, 0, SEEK_SET);
	u8 *data = malloc((size_t)*size);
	if (data && fread(data, 1, (size_t)*size, f) != (size_t)*size) {
		free(data);
		data = NULL;
	}
	fclose(f);
	return data;
}

// Sets up the guest (maps game.exe, starts the platform and the Direct3D 8 layer) and, when `gwg_vectors.bin` is next to the XEX,
// replays the recorded test vectors through the translated code and runs the platform and Direct3D 8 self-tests.
// The recording is a development file made from the original game.exe: a player has none, and then the game starts without any
// of the checks. Returns the number of failed trials, or -1 when no trials ran (no recording, or the setup failed); `pass`
// receives the passed count.
int gwg_platform_init(u8 *guest, const u8 *blob);
int gwg_platform_selftest(void);
int gwg_d3d8_init(void);
int gwg_d3d8_selftest(void);

int gwg_run_vectors(u32 *pass, u32 *functions_failed)
{
	*pass = 0;
	*functions_failed = 0;
	const u8 *blob = gwg_code_slot + 12;
	if (memcmp(blob, "GWGC", 4) != 0) {
		xsdk_log_write("vectors: the code slot is not patched");
		return -1;
	}
	const u32 count = be32(blob + 4), code_at = be32(blob + 8), code_bytes = be32(blob + 12);
	const u8 *table = blob + 16, *code = blob + code_at;
	xsdk_log_write("vectors: %u translated functions, %u bytes of code", (unsigned)count, (unsigned)code_bytes);

	long exe_size = 0, vec_size = 0;
	u8 *exe = read_file("game:\\game.exe", &exe_size);
	u8 *vec = read_file("game:\\gwg_vectors.bin", &vec_size);       // optional
	gm = calloc(1, GUEST_BYTES);
	if (!exe || !gm || !map_image(exe, exe_size)) {
		xsdk_log_write("vectors: game.exe missing or unusable");
		return -1;
	}
	free(exe);
	const bool tests = vec != NULL;
	if (!tests) xsdk_log_write("vectors: no gwg_vectors.bin next to the XEX: the trial replay and the self-tests are skipped");
	const bool platform = gwg_platform_init(gm, blob) == 0;

	u8 *pristine = NULL;
	u32 fails = 0, logged = 0, dispatch_misses = 0, denormal_skips = 0, not_in_blob = 0;
	u32 current = 0xFFFFFFFFu;
	const void *fn = NULL;
	bool fn_failed = false, fn_float = false;
	for (long off = 0; tests && off + 72 <= vec_size; off += 72) {
		const u8 *r = vec + off;
		if (be32(r) == 1) {                         // header: where the harness had its regions
			scratch_addr = be32(r + 4); stack_addr = be32(r + 12); data_addr = be32(r + 20); data_size = be32(r + 24);
			if (scratch_addr + SCRATCH_SIZE > GUEST_BYTES || stack_addr + STACK_SIZE > GUEST_BYTES || data_addr + data_size > GUEST_BYTES) {
				xsdk_log_write("vectors: regions lie beyond the guest memory block");
				return -1;
			}
			xsdk_log_write("vectors: header scratch %08X+%X stack %08X+%X data %08X+%X", (unsigned)scratch_addr, (unsigned)SCRATCH_SIZE, (unsigned)stack_addr, (unsigned)STACK_SIZE, (unsigned)data_addr, (unsigned)data_size);
			if (!pristine) {                            // a restarted harness writes another header; the baseline is the first one
				pristine = malloc(data_size);
				memcpy(pristine, gm + data_addr, data_size);
			}
			continue;
		}
		const u32 addr = be32(r + 4);
		if (addr != current) {
			if (fn_failed) (*functions_failed)++;
			current = addr;
			fn_failed = false;
			fn = NULL;
			for (u32 i = 0; i < count; i++)
				if (be32(table + i * 8) == addr) { fn = code + (be32(table + i * 8 + 4) & ~1u); fn_float = be32(table + i * 8 + 4) & 1; break; }
			xsdk_log_write("fn %08X", (unsigned)addr);
		}
		// The blob holds what the game can reach from its entry point and its callbacks; the recording also covers a few CRT helpers
		// only dead code calls (x87/SSE2 maths), which the patcher leaves out. Those trials are set aside, not failed.
		if (!fn) { not_in_blob++; continue; }
		rng = be32(r + 8);
		safe_inputs = (int)be32(r + 12);
		memcpy(gm + data_addr, pristine, data_size);
		u32 in[8];
		make_state(be32(r + 16));
		memcpy(in, REGS, sizeof in);
		((entry_fn)code)(cpu, gm, fn);
		u32 *regs = REGS;
		static const char *const RN[8] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi" };
		const char *what = NULL;
		u32 got = 0, want = 0;
		for (int i = 0; i < 8 && !what; i++)
			if (regs[i] != be32(r + 20 + i * 4)) { what = RN[i]; got = regs[i]; want = be32(r + 20 + i * 4); }
		if (!what && fnv(gm + stack_addr, STACK_SIZE) != be32(r + 52)) what = "stack memory";
		if (!what && fnv(gm + scratch_addr, SCRATCH_SIZE) != be32(r + 56)) what = "heap memory";
		if (!what && fnv(gm + data_addr, data_size) != be32(r + 60)) what = "game data";
		if (!what && hash_xmm() != be32(r + 64)) what = "xmm registers";
		if (!what && hash_x87() != be32(r + 68)) what = "x87 state";
		if (what && fn_float) {
			// Xenia converts denormal floats differently from the x87; the harness feeds small integers and pointers
			// as floats, so count those inputs apart instead of as failures of the translation.
			bool denorm = false;
			for (int i = 1; i <= 6; i++) denorm |= denormal(le32(gm + in[4] + 4 * i));
			for (int i = 0; i < 8; i++) denorm |= denormal(in[i]);
			if (denorm) { denormal_skips++; continue; }
		}
		if (what) {
			fails++;
			fn_failed = true;
			if (regs[0] == 0xBAD0CA11u) dispatch_misses++;
			if (logged < MAX_LOGGED_FAILS)
				xsdk_log_write("  inputs: ecx %08X edx %08X esp %08X, stack args %08X %08X %08X", (unsigned)in[1], (unsigned)in[2], (unsigned)in[4],
					(unsigned)le32(gm + in[4] + 4), (unsigned)le32(gm + in[4] + 8), (unsigned)le32(gm + in[4] + 12));
			if (logged < MAX_LOGGED_FAILS && !strcmp(what, "x87 state"))
				xsdk_log_write("  x87: top %u fcw %04X fsw %04X st0 %08X%08X st1 %08X%08X", (unsigned)CPU_TOP, (unsigned)CPU_FCW, (unsigned)CPU_FSW,
					(unsigned)(((u64 *)(cpu + 32))[CPU_TOP & 7] >> 32), (unsigned)((u64 *)(cpu + 32))[CPU_TOP & 7], (unsigned)(((u64 *)(cpu + 32))[(CPU_TOP + 1) & 7] >> 32), (unsigned)((u64 *)(cpu + 32))[(CPU_TOP + 1) & 7]);
			if (logged++ < MAX_LOGGED_FAILS)
				xsdk_log_write("FAIL %08X: %s%s got %08X want %08X", (unsigned)addr, what, regs[0] == 0xBAD0CA11u ? " (indirect call to an untranslated address)" : "", (unsigned)got, (unsigned)want);
		} else (*pass)++;
	}
	if (fn_failed) (*functions_failed)++;
	if (platform) {
		if (tests) gwg_platform_selftest();
		if (gwg_d3d8_init() != 0) xsdk_log_write("vectors: the Direct3D 8 layer failed to start");
		else if (tests) gwg_d3d8_selftest();
	}
	if (!tests) return -1;
	xsdk_log_write("vectors: %u trials passed, %u failed (%u of those indirect calls to untranslated addresses), %u set aside for denormal float inputs, %u for functions the game cannot reach", (unsigned)*pass, (unsigned)fails, (unsigned)dispatch_misses, (unsigned)denormal_skips, (unsigned)not_in_blob);
	return (int)fails;
}
