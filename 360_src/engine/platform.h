// What the platform pieces (kernel32, d3d8, ...) share: the guest memory, its heap, and the stand-in functions
// translated code calls.
#ifndef GWG_PLATFORM_H
#define GWG_PLATFORM_H
#include <stdbool.h>
#include <stdint.h>

typedef uint32_t u32;
typedef int32_t s32;
typedef uint8_t u8;
typedef uint64_t u64;

u8 *gwg_guest(void);
u32 gwg_get32(u32 address);
void gwg_put32(u32 address, u32 value);
static inline u32 gwg_get16(u32 a) { return gwg_guest()[a] | gwg_guest()[a + 1] << 8; }

// The guest heap (also behind HeapAlloc and VirtualAlloc). 16-byte aligned; returns 0 when full.
u32 gwg_alloc(u32 bytes);
void gwg_free(u32 address);

// The n-th 32-bit argument of the stdcall import or method being served.
u32 gwg_arg(u32 n);

// A stand-in for a function the guest calls through a vtable or pointer: returns its guest address. `argbytes` is what
// the callee pops (stdcall, `this` included). Returns 0 when the patched blob has no spare stub left.
u32 gwg_stub(const char *name, u32 argbytes, u32 (*fn)(void));
const char *gwg_current_stub(void);       // the name of the stand-in being called (for handlers shared by many methods)

// Runs a stub (or any guest function) from native code: pushes the arguments, runs it through the entry stub.
bool gwg_call(u32 guest_function, u32 nargs, const u32 *args, u32 *eax);

// Calls a guest function from native code while a guest call is in progress (a COM method on the game's own object).
u32 gwg_call_guest(u32 guest_function, u32 nargs, const u32 *args);

// CoCreateInstance(CLSID_FilterGraph): the stand-in for DirectShow (dshow.c). 0x80040154 for any other class.
u32 gwg_dshow_create(u32 clsid, u32 iid, u32 ppv);
u32 gwg_dmusic_create(u32 clsid, u32 iid, u32 ppv);       // the DirectMusic loader and performance (silent stand-ins)

int gwg_platform_init(u8 *guest, const u8 *blob);
int gwg_platform_selftest(void);

// The JVS I/O board on COM2 (dxsup.c)
void gwg_jvs_open(void);
bool gwg_jvs_addressed(void);
u32 gwg_jvs_pending(void);
u32 gwg_jvs_read(u8 *out, u32 n);
void gwg_jvs_write(const u8 *bytes, u32 len);

int gwg_d3d8_init(void);
int gwg_d3d8_selftest(void);
void gwg_memory_report(const char *tag);
// Puts the test menu's Japanese text in English, in the guest image, before the game starts.
void gwg_patch_game_text(void);

#endif
