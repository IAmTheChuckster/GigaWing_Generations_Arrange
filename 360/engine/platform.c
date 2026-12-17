// Platform layer, first slice: the bridge from translated code to native code, and the core of KERNEL32.
//
// Every import of game.exe has a stub address in the guest address space; the game's import table points at it, and
// the patcher generated a thunk for it that calls gwg_host_call() below. Arguments are read from the guest stack
// (stdcall, so the callee pops them: the thunk pops what we report in the cell at guest 0x24).
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <xsdk/kernel.h>
#include <xsdk/log.h>

#include "platform.h"

#define GUEST_BYTES (16u << 20)
#define HOST_CELL 0x20          // the native address of gwg_host_call, as a big-endian word
#define POP_CELL 0x24           // the stdcall pop size of the call in progress, a guest (little-endian) word
#define HEAP_LO 0x00800000u
#define HEAP_HI 0x00E00000u

extern const u8 gwg_code_slot[];

static u8 *gm;
u8 *gwg_guest(void) { return gm; }

static inline u32 le32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static inline void put32(u32 a, u32 v) { gm[a] = (u8)v; gm[a + 1] = (u8)(v >> 8); gm[a + 2] = (u8)(v >> 16); gm[a + 3] = (u8)(v >> 24); }
static inline u32 get32(u32 a) { return le32(gm + a); }
static inline u32 be32(const u8 *p) { return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static u32 esp_now;
#define ARG(n) get32(esp_now + 4 + 4 * (n))
u32 gwg_get32(u32 a) { return get32(a); }
void gwg_put32(u32 a, u32 v) { put32(a, v); }
u32 gwg_arg(u32 n) { return ARG(n); }

// ---- the guest heap: first fit over a block list, 16-byte aligned payloads ----------------------------------
typedef struct { u32 start, size; bool used; } block_t;
#define MAX_BLOCKS 8192
static block_t blocks[MAX_BLOCKS];
static u32 nblocks;

static u32 heap_alloc(u32 size)
{
	size = (size + 15) & ~15u;
	if (!size) size = 16;
	if (!nblocks) { blocks[0] = (block_t){ HEAP_LO, HEAP_HI - HEAP_LO, false }; nblocks = 1; }
	for (u32 i = 0; i < nblocks; i++) {
		if (blocks[i].used || blocks[i].size < size) continue;
		if (blocks[i].size > size && nblocks < MAX_BLOCKS) {
			memmove(&blocks[i + 2], &blocks[i + 1], (nblocks - i - 1) * sizeof(block_t));
			blocks[i + 1] = (block_t){ blocks[i].start + size, blocks[i].size - size, false };
			blocks[i].size = size;
			nblocks++;
		}
		blocks[i].used = true;
		return blocks[i].start;
	}
	return 0;
}

static block_t *heap_find(u32 p)
{
	for (u32 i = 0; i < nblocks; i++) if (blocks[i].used && blocks[i].start == p) return &blocks[i];
	return NULL;
}

u32 gwg_alloc(u32 bytes) { return heap_alloc(bytes); }

static bool heap_free(u32 p)
{
	block_t *b = heap_find(p);
	if (!b) return false;
	b->used = false;
	const u32 i = (u32)(b - blocks);
	if (i + 1 < nblocks && !blocks[i + 1].used) { blocks[i].size += blocks[i + 1].size; memmove(&blocks[i + 1], &blocks[i + 2], (nblocks - i - 2) * sizeof(block_t)); nblocks--; }
	if (i > 0 && !blocks[i - 1].used) { blocks[i - 1].size += blocks[i].size; memmove(&blocks[i], &blocks[i + 1], (nblocks - i - 1) * sizeof(block_t)); nblocks--; }
	return true;
}

void gwg_free(u32 a) { heap_free(a); }

// ---- state ------------------------------------------------------------------------------------------------------
static u32 last_error;
static u32 tls[64];
static bool tls_used[64];
static u32 heap_handles;

#define HEAP_ZERO_MEMORY 8

// ---- KERNEL32 ---------------------------------------------------------------------------------------------------
static u32 k_GetLastError(void) { return last_error; }
static u32 k_SetLastError(void) { last_error = ARG(0); return 0; }
static u32 k_HeapCreate(void) { return 0x1000 + ++heap_handles; }
static u32 k_HeapDestroy(void) { return 1; }
static u32 k_GetProcessHeap(void) { return 0x1000; }
static u32 k_HeapAlloc(void)
{
	const u32 flags = ARG(1), size = ARG(2);
	const u32 p = heap_alloc(size);
	if (!p) { last_error = 8; return 0; }
	if (flags & HEAP_ZERO_MEMORY) memset(gm + p, 0, size);
	return p;
}
static u32 k_HeapFree(void) { return ARG(2) ? heap_free(ARG(2)) : 1; }
static u32 k_HeapSize(void) { block_t *b = heap_find(ARG(2)); return b ? b->size : 0xFFFFFFFFu; }
static u32 k_HeapReAlloc(void)
{
	const u32 flags = ARG(1), old = ARG(2), size = ARG(3);
	block_t *b = heap_find(old);
	if (!b) return 0;
	const u32 oldsize = b->size;
	if (((size + 15) & ~15u) <= oldsize) return old;
	const u32 p = heap_alloc(size);
	if (!p) { last_error = 8; return 0; }
	memcpy(gm + p, gm + old, oldsize);
	if (flags & HEAP_ZERO_MEMORY) memset(gm + p + oldsize, 0, ((size + 15) & ~15u) - oldsize);
	heap_free(old);
	return p;
}
static u32 k_VirtualAlloc(void)
{
	const u32 size = ARG(1);
	const u32 p = heap_alloc((size + 0xFFF) & ~0xFFFu);
	if (p) memset(gm + p, 0, size);
	else last_error = 8;
	return p;
}
static u32 k_VirtualFree(void) { return heap_free(ARG(0)); }
static u32 k_TlsAlloc(void) { for (u32 i = 0; i < 64; i++) if (!tls_used[i]) { tls_used[i] = true; tls[i] = 0; return i; } return 0xFFFFFFFFu; }
static u32 k_TlsFree(void) { const u32 i = ARG(0); if (i < 64) tls_used[i] = false; return i < 64; }
static u32 k_TlsSetValue(void) { const u32 i = ARG(0); if (i >= 64 || !tls_used[i]) return 0; tls[i] = ARG(1); return 1; }
static u32 k_TlsGetValue(void) { const u32 i = ARG(0); last_error = 0; return i < 64 ? tls[i] : 0; }
static u32 k_Interlocked_inc(void) { const u32 v = get32(ARG(0)) + 1; put32(ARG(0), v); return v; }
static u32 k_Interlocked_dec(void) { const u32 v = get32(ARG(0)) - 1; put32(ARG(0), v); return v; }
static u32 k_InterlockedExchange(void) { const u32 old = get32(ARG(0)); put32(ARG(0), ARG(1)); return old; }
static u32 k_nothing(void) { return 0; }
static u32 k_one(void) { return 1; }
static u32 k_MulDiv(void)
{
	const s32 a = (s32)ARG(0), b = (s32)ARG(1), c = (s32)ARG(2);
	if (!c) return 0xFFFFFFFFu;
	const long long n = (long long)a * b, d = c;
	const long long r = (n >= 0) == (d > 0) ? (n + (d > 0 ? d : -d) / 2) / d : (n - (d > 0 ? d : -d) / 2) / d;
	return (u32)(s32)r;
}
static u64 system_time(void) { u64 t = 0; KeQuerySystemTime(&t); return t; }
static u32 k_GetTickCount(void) { return (u32)(system_time() / 10000); }
static u32 k_QueryPerformanceCounter(void) { const u64 t = system_time(); put32(ARG(0), (u32)t); put32(ARG(0) + 4, (u32)(t >> 32)); return 1; }
static u32 k_GetSystemTimeAsFileTime(void) { const u64 t = system_time(); put32(ARG(0), (u32)t); put32(ARG(0) + 4, (u32)(t >> 32)); return 0; }
static u32 k_Sleep(void)
{
	const int64_t interval = -(int64_t)ARG(0) * 10000;
	KeDelayExecutionThread(1, 0, &interval);
	return 0;
}
static u32 k_GetModuleHandleA(void) { return ARG(0) ? 0 : 0x400000; }
static u32 k_GetCurrentThreadId(void) { return 1; }
static u32 k_GetCurrentProcess(void) { return 0xFFFFFFFFu; }
static u32 k_GetCurrentThread(void) { return 0xFFFFFFFEu; }
static u32 k_GetVersionExA(void)
{
	const u32 p = ARG(0);
	put32(p + 4, 5); put32(p + 8, 1); put32(p + 12, 2600); put32(p + 16, 2);       // Windows XP
	gm[p + 20] = 0;
	return 1;
}
static u32 k_GetStartupInfoA(void) { const u32 p = ARG(0); memset(gm + p, 0, 68); put32(p, 68); return 0; }
static u32 k_GetStdHandle(void) { return 0x20 + (ARG(0) & 3); }
static u32 k_GetFileType(void) { return 2; }
static u32 k_SetHandleCount(void) { return ARG(0); }
static u32 k_GetACP(void) { return 1252; }
static u32 k_GetOEMCP(void) { return 437; }
static u32 k_GetUserDefaultLCID(void) { return 0x409; }
static u32 k_IsValidCodePage(void) { return 1; }
static u32 k_IsProcessorFeaturePresent(void) { return 0; }
static u32 k_SetUnhandledExceptionFilter(void) { return 0; }
static u32 k_GetCommandLineA(void)
{
	static u32 p;
	if (!p) { p = heap_alloc(16); memcpy(gm + p, "game.exe", 9); }
	return p;
}
static u32 k_GetEnvironmentStrings(void)
{
	static u32 p;
	if (!p) { p = heap_alloc(16); memset(gm + p, 0, 16); }
	return p;
}
u32 gwg_d3d8_create(void);
static u32 k_Direct3DCreate8(void) { return gwg_d3d8_create(); }
static u32 k_ExitProcess(void) { xsdk_log_write("platform: ExitProcess(%u)", (unsigned)ARG(0)); return 0; }

// ---- the table: every import of game.exe with its stdcall argument bytes -----------------------------------------
typedef struct { const char *name; u32 args; u32 (*fn)(void); } import_def;
#define D(n, a, f) { n, a, f }
static const import_def defs[] = {
	// KERNEL32
	D("KERNEL32.dll!Sleep", 4, k_Sleep), D("KERNEL32.dll!FreeLibrary", 4, k_one), D("KERNEL32.dll!LoadLibraryA", 4, k_nothing),
	D("KERNEL32.dll!CreateFileA", 28, k_nothing), D("KERNEL32.dll!GetFileSize", 8, k_nothing), D("KERNEL32.dll!SetFilePointer", 16, k_nothing),
	D("KERNEL32.dll!WriteFile", 20, k_nothing), D("KERNEL32.dll!ReadFile", 20, k_nothing), D("KERNEL32.dll!SetCurrentDirectoryA", 4, k_one),
	D("KERNEL32.dll!FindFirstFileA", 8, k_nothing), D("KERNEL32.dll!GetLastError", 0, k_GetLastError), D("KERNEL32.dll!FindClose", 4, k_one),
	D("KERNEL32.dll!FindNextFileA", 8, k_nothing), D("KERNEL32.dll!GetCurrentDirectoryA", 8, k_nothing), D("KERNEL32.dll!CloseHandle", 4, k_one),
	D("KERNEL32.dll!MultiByteToWideChar", 24, k_nothing), D("KERNEL32.dll!LeaveCriticalSection", 4, k_nothing),
	D("KERNEL32.dll!EnterCriticalSection", 4, k_nothing), D("KERNEL32.dll!GetExitCodeThread", 8, k_nothing),
	D("KERNEL32.dll!CreateThread", 24, k_nothing), D("KERNEL32.dll!SuspendThread", 4, k_nothing), D("KERNEL32.dll!ResumeThread", 4, k_nothing),
	D("KERNEL32.dll!TerminateThread", 8, k_nothing), D("KERNEL32.dll!SetThreadPriority", 8, k_one),
	D("KERNEL32.dll!EscapeCommFunction", 8, k_nothing), D("KERNEL32.dll!GetCommModemStatus", 8, k_nothing),
	D("KERNEL32.dll!ClearCommError", 12, k_nothing), D("KERNEL32.dll!SetCommTimeouts", 8, k_nothing), D("KERNEL32.dll!GetCommTimeouts", 8, k_nothing),
	D("KERNEL32.dll!SetCommMask", 8, k_nothing), D("KERNEL32.dll!SetCommState", 8, k_nothing), D("KERNEL32.dll!GetCommState", 8, k_nothing),
	D("KERNEL32.dll!SetupComm", 12, k_nothing), D("KERNEL32.dll!GetCurrentThreadId", 0, k_GetCurrentThreadId),
	D("KERNEL32.dll!SetEvent", 4, k_one), D("KERNEL32.dll!ResetEvent", 4, k_one), D("KERNEL32.dll!MulDiv", 12, k_MulDiv),
	D("KERNEL32.dll!WaitForMultipleObjects", 16, k_nothing), D("KERNEL32.dll!InterlockedIncrement", 4, k_Interlocked_inc),
	D("KERNEL32.dll!InterlockedDecrement", 4, k_Interlocked_dec), D("KERNEL32.dll!CreateEventA", 16, k_one),
	D("KERNEL32.dll!GetSystemInfo", 4, k_nothing), D("KERNEL32.dll!VirtualFree", 12, k_VirtualFree),
	D("KERNEL32.dll!GetCurrentProcess", 0, k_GetCurrentProcess), D("KERNEL32.dll!VirtualAlloc", 16, k_VirtualAlloc),
	D("KERNEL32.dll!GetProcAddress", 8, k_nothing), D("KERNEL32.dll!InitializeCriticalSection", 4, k_nothing),
	D("KERNEL32.dll!GetThreadPriority", 4, k_nothing), D("KERNEL32.dll!GetCurrentThread", 0, k_GetCurrentThread),
	D("KERNEL32.dll!GetTickCount", 0, k_GetTickCount), D("KERNEL32.dll!GetStartupInfoA", 4, k_GetStartupInfoA),
	D("KERNEL32.dll!HeapFree", 12, k_HeapFree), D("KERNEL32.dll!GetFullPathNameA", 16, k_nothing), D("KERNEL32.dll!ExitThread", 4, k_nothing),
	D("KERNEL32.dll!RtlUnwind", 16, k_nothing), D("KERNEL32.dll!HeapAlloc", 12, k_HeapAlloc), D("KERNEL32.dll!HeapReAlloc", 16, k_HeapReAlloc),
	D("KERNEL32.dll!GetCommandLineA", 0, k_GetCommandLineA), D("KERNEL32.dll!TerminateProcess", 8, k_ExitProcess),
	D("KERNEL32.dll!HeapSize", 12, k_HeapSize), D("KERNEL32.dll!GetStdHandle", 4, k_GetStdHandle),
	D("KERNEL32.dll!GetModuleFileNameA", 12, k_nothing), D("KERNEL32.dll!UnhandledExceptionFilter", 4, k_nothing),
	D("KERNEL32.dll!FreeEnvironmentStringsA", 4, k_one), D("KERNEL32.dll!GetEnvironmentStrings", 0, k_GetEnvironmentStrings),
	D("KERNEL32.dll!FreeEnvironmentStringsW", 4, k_one), D("KERNEL32.dll!GetEnvironmentStringsW", 0, k_GetEnvironmentStrings),
	D("KERNEL32.dll!SetHandleCount", 4, k_SetHandleCount), D("KERNEL32.dll!GetFileType", 4, k_GetFileType),
	D("KERNEL32.dll!TlsAlloc", 0, k_TlsAlloc), D("KERNEL32.dll!SetLastError", 4, k_SetLastError), D("KERNEL32.dll!TlsFree", 4, k_TlsFree),
	D("KERNEL32.dll!TlsSetValue", 8, k_TlsSetValue), D("KERNEL32.dll!TlsGetValue", 4, k_TlsGetValue), D("KERNEL32.dll!HeapDestroy", 4, k_HeapDestroy),
	D("KERNEL32.dll!HeapCreate", 12, k_HeapCreate), D("KERNEL32.dll!VirtualProtect", 16, k_one), D("KERNEL32.dll!VirtualQuery", 12, k_nothing),
	D("KERNEL32.dll!LCMapStringA", 24, k_nothing), D("KERNEL32.dll!LCMapStringW", 24, k_nothing), D("KERNEL32.dll!GetOEMCP", 0, k_GetOEMCP),
	D("KERNEL32.dll!GetCPInfo", 8, k_nothing), D("KERNEL32.dll!GetUserDefaultLCID", 0, k_GetUserDefaultLCID),
	D("KERNEL32.dll!EnumSystemLocalesA", 8, k_nothing), D("KERNEL32.dll!IsValidLocale", 8, k_one), D("KERNEL32.dll!IsValidCodePage", 4, k_IsValidCodePage),
	D("KERNEL32.dll!GetStringTypeA", 20, k_nothing), D("KERNEL32.dll!GetStringTypeW", 16, k_nothing), D("KERNEL32.dll!IsBadWritePtr", 8, k_nothing),
	D("KERNEL32.dll!GetDriveTypeA", 4, k_nothing), D("KERNEL32.dll!QueryPerformanceCounter", 4, k_QueryPerformanceCounter),
	D("KERNEL32.dll!GetCurrentProcessId", 0, k_one), D("KERNEL32.dll!GetSystemTimeAsFileTime", 4, k_GetSystemTimeAsFileTime),
	D("KERNEL32.dll!SetStdHandle", 8, k_one), D("KERNEL32.dll!FlushFileBuffers", 4, k_one),
	D("KERNEL32.dll!SetUnhandledExceptionFilter", 4, k_SetUnhandledExceptionFilter), D("KERNEL32.dll!IsBadReadPtr", 8, k_nothing),
	D("KERNEL32.dll!IsBadCodePtr", 4, k_nothing), D("KERNEL32.dll!SetEndOfFile", 4, k_one), D("KERNEL32.dll!GetLocaleInfoW", 16, k_nothing),
	D("KERNEL32.dll!GetProcessHeap", 0, k_GetProcessHeap), D("KERNEL32.dll!IsProcessorFeaturePresent", 4, k_IsProcessorFeaturePresent),
	D("KERNEL32.dll!GetLocaleInfoA", 16, k_nothing), D("KERNEL32.dll!GetVersionExA", 4, k_GetVersionExA),
	D("KERNEL32.dll!DeleteCriticalSection", 4, k_nothing), D("KERNEL32.dll!InterlockedExchange", 8, k_InterlockedExchange),
	D("KERNEL32.dll!RaiseException", 16, k_nothing), D("KERNEL32.dll!ExitProcess", 4, k_ExitProcess), D("KERNEL32.dll!GetACP", 0, k_GetACP),
	D("KERNEL32.dll!WideCharToMultiByte", 32, k_nothing), D("KERNEL32.dll!GetModuleHandleA", 4, k_GetModuleHandleA),
	// DINPUT8, DSOUND, WINMM, COMCTL32, IMM32, d3d8: later slices
	D("DINPUT8.dll!DirectInput8Create", 20, k_nothing), D("DSOUND.dll!#1", 12, k_nothing),
	D("WINMM.dll!timeEndPeriod", 4, k_nothing), D("WINMM.dll!timeGetTime", 0, k_GetTickCount), D("WINMM.dll!timeKillEvent", 4, k_nothing),
	D("WINMM.dll!timeSetEvent", 20, k_nothing), D("WINMM.dll!timeBeginPeriod", 4, k_nothing), D("COMCTL32.dll!InitCommonControlsEx", 4, k_one),
	D("IMM32.dll!ImmGetContext", 4, k_nothing), D("IMM32.dll!ImmReleaseContext", 8, k_one), D("IMM32.dll!ImmGetCompositionStringA", 16, k_nothing),
	D("IMM32.dll!ImmSetOpenStatus", 8, k_nothing), D("IMM32.dll!ImmGetOpenStatus", 4, k_nothing), D("IMM32.dll!ImmIsIME", 4, k_nothing),
	D("d3d8.dll!Direct3DCreate8", 4, k_Direct3DCreate8),
	// USER32: the window and message calls have no meaning on the console; they report success or nothing
	D("USER32.dll!GetWindowLongA", 8, k_nothing), D("USER32.dll!SetCursorPos", 8, k_one), D("USER32.dll!SetWindowLongA", 12, k_nothing),
	D("USER32.dll!GetKeyboardLayout", 4, k_nothing), D("USER32.dll!SetPropA", 12, k_one), D("USER32.dll!ShowCursor", 4, k_nothing),
	D("USER32.dll!TranslateMessage", 4, k_nothing), D("USER32.dll!GetDC", 4, k_nothing), D("USER32.dll!SetFocus", 4, k_nothing),
	D("USER32.dll!GetClientRect", 8, k_nothing), D("USER32.dll!RemovePropA", 8, k_nothing), D("USER32.dll!GetPropA", 8, k_nothing),
	D("USER32.dll!KillTimer", 8, k_one), D("USER32.dll!FillRect", 12, k_one), D("USER32.dll!PostQuitMessage", 4, k_nothing),
	D("USER32.dll!RegisterClassExA", 4, k_one), D("USER32.dll!GetWindowRect", 8, k_nothing), D("USER32.dll!ScreenToClient", 8, k_one),
	D("USER32.dll!SetTimer", 16, k_one), D("USER32.dll!DestroyWindow", 4, k_one), D("USER32.dll!CreateWindowExA", 48, k_one),
	D("USER32.dll!PostThreadMessageA", 16, k_one), D("USER32.dll!GetQueueStatus", 4, k_nothing), D("USER32.dll!MsgWaitForMultipleObjects", 20, k_nothing),
	D("USER32.dll!RegisterWindowMessageA", 4, k_one), D("USER32.dll!DispatchMessageA", 4, k_nothing), D("USER32.dll!AdjustWindowRectEx", 16, k_one),
	D("USER32.dll!SetWindowTextA", 8, k_one), D("USER32.dll!EnableWindow", 8, k_one), D("USER32.dll!CallWindowProcA", 20, k_nothing),
	D("USER32.dll!LoadCursorA", 8, k_one), D("USER32.dll!MoveWindow", 24, k_one), D("USER32.dll!SendMessageA", 16, k_nothing),
	D("USER32.dll!MessageBoxA", 16, k_one), D("USER32.dll!FindWindowA", 8, k_nothing), D("USER32.dll!PeekMessageA", 20, k_nothing),
	D("USER32.dll!ReleaseDC", 8, k_one), D("USER32.dll!DefWindowProcA", 16, k_nothing), D("USER32.dll!GetCursorPos", 4, k_one),
	D("USER32.dll!ClientToScreen", 8, k_one), D("USER32.dll!ShowWindow", 8, k_one),
	// GDI32, ADVAPI32, SHELL32, ole32
	D("GDI32.dll!GetStockObject", 4, k_one), D("GDI32.dll!TextOutA", 20, k_one), D("GDI32.dll!SelectObject", 8, k_one), D("GDI32.dll!DeleteObject", 4, k_one),
	D("GDI32.dll!SetBkMode", 8, k_one), D("GDI32.dll!SetBkColor", 8, k_one), D("GDI32.dll!CreateFontA", 56, k_one), D("GDI32.dll!SetTextColor", 8, k_one),
	D("GDI32.dll!CreateSolidBrush", 4, k_one), D("ADVAPI32.dll!RegCloseKey", 4, k_nothing), D("ADVAPI32.dll!RegQueryValueExA", 24, k_one),
	D("ADVAPI32.dll!RegOpenKeyA", 12, k_one), D("SHELL32.dll!DragFinish", 4, k_nothing), D("SHELL32.dll!DragQueryFileA", 16, k_nothing),
	D("ole32.dll!CoFreeUnusedLibraries", 0, k_nothing), D("ole32.dll!CoInitialize", 4, k_nothing), D("ole32.dll!CoTaskMemFree", 4, k_nothing),
	D("ole32.dll!CoTaskMemAlloc", 4, k_nothing), D("ole32.dll!CoUninitialize", 0, k_nothing), D("ole32.dll!CoInitializeEx", 8, k_nothing),
	D("ole32.dll!CoCreateInstance", 20, k_nothing),
};
#define NDEFS (sizeof defs / sizeof defs[0])

// The imports of this game.exe, in the order the patcher numbered them.
typedef struct { const import_def *def; const char *name; u32 stub; u32 offset; bool warned; } bound_t;
#define MAX_IMPORTS 1536
#define STUB_BASE 0x00F00000u
static bound_t bound[MAX_IMPORTS];
static import_def dyn_defs[MAX_IMPORTS];
static u32 nbound, nimports;
static const u8 *code_base;
static u32 spare_total, spare_used;

u32 gwg_stub(const char *name, u32 argbytes, u32 (*fn)(void))
{
	if (spare_used >= spare_total) return 0;
	const u32 i = nimports + spare_used++;
	dyn_defs[i] = (import_def){ name, argbytes, fn };
	bound[i].def = &dyn_defs[i];
	bound[i].name = name;
	if (i >= nbound) nbound = i + 1;
	return bound[i].stub;
}

u32 gwg_host_call(u32 index, u32 esp, u8 *guest)
{
	gm = guest;
	esp_now = esp;
	if (index >= nbound) { put32(POP_CELL, 0); return 0; }
	bound_t *b = &bound[index];
	if (!b->def) {
		if (!b->warned) { b->warned = true; xsdk_log_write("platform: unknown import %s", b->name); }
		put32(POP_CELL, 0);
		return 0;
	}
	put32(POP_CELL, b->def->args);
	return b->def->fn();
}

// The blob's table of (guest address, code offset) pairs is sorted by address.
static u32 table_offset(const u8 *table, u32 count, u32 key)
{
	u32 lo = 0, hi = count;
	while (lo < hi) {
		const u32 mid = (lo + hi) / 2, k = be32(table + mid * 8);
		if (k == key) return be32(table + mid * 8 + 4) & ~1u;
		if (k < key) lo = mid + 1; else hi = mid;
	}
	return 0;
}

// Binds the patched blob's imports to the table above and fills the game's import address table.
int gwg_platform_init(u8 *guest, const u8 *blob)
{
	gm = guest;
	spare_used = 0;
	nblocks = 0; last_error = 0; memset(tls_used, 0, sizeof tls_used);
	const u32 count = be32(blob + 4), code_at = be32(blob + 8), code_bytes = be32(blob + 12);
	const u8 *table = blob + 16;
	code_base = blob + code_at;
	const u8 *imp = blob + code_at + code_bytes;
	if (memcmp(imp, "GWGI", 4) != 0) { xsdk_log_write("platform: the blob has no import table"); return -1; }
	nimports = be32(imp + 4);
	const u32 spare = be32(imp + 8);
	nbound = nimports;
	if (nimports + spare > MAX_IMPORTS) return -1;
	const char *strs = (const char *)imp + 12 + nimports * 12;
	u32 unknown = 0;
	for (u32 i = 0; i < nimports; i++) {
		const u8 *e = imp + 12 + i * 12;
		bound_t *b = &bound[i];
		b->name = strs + be32(e + 8);
		b->stub = be32(e + 4);
		b->def = NULL;
		for (u32 k = 0; k < NDEFS; k++) if (!strcmp(defs[k].name, b->name)) { b->def = &defs[k]; break; }
		if (!b->def) unknown++;
		b->offset = table_offset(table, count, b->stub);
		put32(be32(e), b->stub);
	}
	for (u32 i = nimports; i < nimports + spare; i++) {      // spare stubs: COM methods and the like, handed out by gwg_stub()
		bound_t *b = &bound[i];
		b->stub = STUB_BASE + 16 * i;
		b->def = NULL; b->name = "(unused)";
		b->offset = table_offset(table, count, b->stub);
	}
	spare_total = spare;
	// where the native entry is, for the thunks (as a big-endian word at guest 0x20)
	const u32 fp = (u32)(uintptr_t)gwg_host_call;
	gm[HOST_CELL] = (u8)(fp >> 24); gm[HOST_CELL + 1] = (u8)(fp >> 16); gm[HOST_CELL + 2] = (u8)(fp >> 8); gm[HOST_CELL + 3] = (u8)fp;
	xsdk_log_write("platform: %u imports bound, %u without an implementation", (unsigned)nbound, (unsigned)unknown);
	return 0;
}

// ---- self test: call stubs the way translated code does ---------------------------------------------------------
typedef u32 (*entry_fn)(void *cpu_block, void *guest_base, const void *function);
static u8 cpu[256] __attribute__((aligned(16)));
#define STACK_TOP 0x001D8000u

static int checks, bad;
static void expect(bool ok, const char *what)
{
	checks++;
	if (!ok) { bad++; xsdk_log_write("FAIL: platform: %s", what); }
}

bool gwg_call(u32 function, u32 nargs, const u32 *args, u32 *eax)
{
	const u32 i = (function - STUB_BASE) / 16;
	if (function < STUB_BASE || i >= nbound) return false;
	u32 esp = STACK_TOP - 0x1000;
	for (u32 k = nargs; k > 0; k--) { esp -= 4; put32(esp, args[k - 1]); }
	esp -= 4; put32(esp, 0xDEAD0000u);
	memset(cpu, 0, sizeof cpu);
	u32 *regs = (u32 *)cpu;
	regs[4] = esp;
	((entry_fn)code_base)(cpu, gm, code_base + bound[i].offset);
	*eax = regs[0];
	return true;
}

static bool call_stub(const char *name, u32 nargs, const u32 *args, u32 *eax)
{
	for (u32 i = 0; i < nbound; i++) {
		if (strcmp(bound[i].name, name)) continue;
		u32 esp = STACK_TOP;
		for (u32 k = nargs; k > 0; k--) { esp -= 4; put32(esp, args[k - 1]); }
		esp -= 4; put32(esp, 0xDEAD0000u);
		const u32 start = esp;
		memset(cpu, 0, sizeof cpu);
		u32 *regs = (u32 *)cpu;
		regs[4] = esp;
		((entry_fn)code_base)(cpu, gm, code_base + bound[i].offset);
		*eax = regs[0];
		const u32 want = start + 4 + (bound[i].def ? bound[i].def->args : 0);
		if (regs[4] != want) { xsdk_log_write("FAIL: platform: %s left esp %08X, wanted %08X", name, (unsigned)regs[4], (unsigned)want); bad++; }
		return true;
	}
	xsdk_log_write("FAIL: platform: no stub for %s", name);
	bad++;
	return false;
}

int gwg_platform_selftest(void)
{
	checks = bad = 0;
	u32 r = 0, a[4];
	a[0] = 0; a[1] = 0x1000; a[2] = 0;
	call_stub("KERNEL32.dll!HeapCreate", 3, a, &r);
	const u32 h = r;
	expect(h != 0, "HeapCreate");
	a[0] = h; a[1] = HEAP_ZERO_MEMORY; a[2] = 100;
	call_stub("KERNEL32.dll!HeapAlloc", 3, a, &r);
	const u32 p = r;
	expect(p >= HEAP_LO && p < HEAP_HI && !(p & 15), "HeapAlloc returns an aligned guest address");
	bool zero = true; for (u32 i = 0; i < 100; i++) zero &= gm[p + i] == 0;
	expect(zero, "HeapAlloc zeroes with HEAP_ZERO_MEMORY");
	gm[p] = 0xAB; gm[p + 99] = 0xCD;
	a[0] = h; a[1] = 0; a[2] = p; a[3] = 300;
	call_stub("KERNEL32.dll!HeapReAlloc", 4, a, &r);
	const u32 q = r;
	expect(q && gm[q] == 0xAB && gm[q + 99] == 0xCD, "HeapReAlloc keeps the contents");
	a[0] = h; a[1] = 0; a[2] = q;
	call_stub("KERNEL32.dll!HeapSize", 3, a, &r);
	expect(r >= 300, "HeapSize");
	call_stub("KERNEL32.dll!HeapFree", 3, a, &r);
	expect(r == 1, "HeapFree");
	a[0] = 0;
	call_stub("KERNEL32.dll!TlsAlloc", 0, a, &r);
	const u32 slot = r;
	a[0] = slot; a[1] = 0x1234;
	call_stub("KERNEL32.dll!TlsSetValue", 2, a, &r);
	expect(r == 1, "TlsSetValue");
	a[0] = slot;
	call_stub("KERNEL32.dll!TlsGetValue", 1, a, &r);
	expect(r == 0x1234, "TlsGetValue");
	a[0] = 5;
	call_stub("KERNEL32.dll!SetLastError", 1, a, &r);
	call_stub("KERNEL32.dll!GetLastError", 0, a, &r);
	expect(r == 5, "SetLastError / GetLastError");
	a[0] = 7; a[1] = 3; a[2] = 2;
	call_stub("KERNEL32.dll!MulDiv", 3, a, &r);
	expect(r == 11, "MulDiv rounds to nearest");
	put32(0x1D0000, 41);
	a[0] = 0x1D0000;
	call_stub("KERNEL32.dll!InterlockedIncrement", 1, a, &r);
	expect(r == 42 && get32(0x1D0000) == 42, "InterlockedIncrement");
	call_stub("KERNEL32.dll!GetTickCount", 0, a, &r);
	const u32 t0 = r;
	a[0] = 20;
	call_stub("KERNEL32.dll!Sleep", 1, a, &r);
	call_stub("KERNEL32.dll!GetTickCount", 0, a, &r);
	expect(r - t0 >= 15 && r - t0 < 2000, "Sleep(20) takes about 20 ms of GetTickCount");
	a[0] = 0;
	call_stub("KERNEL32.dll!GetModuleHandleA", 1, a, &r);
	expect(r == 0x400000, "GetModuleHandleA(NULL)");
	xsdk_log_write("%s: platform stubs: %d checks, %d failed", bad ? "FAIL" : "PASS", checks, bad);
	return bad;
}
