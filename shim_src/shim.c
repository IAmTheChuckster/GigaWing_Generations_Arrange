/*
 * gwg_shim — proxy dinput8.dll for Giga Wing Generations (Taito Type X) on a normal PC.
 *
 * - Replaces the JVS I/O board on COM2 with an emulated one driven by
 *   XInput pads, generic USB (WinMM joystick) pads and the keyboard.
 * - Redirects the hard-coded d:\YOKUSHIN.* files into <game dir>\save\.
 * - Optional windowed mode (hooks IDirect3D8::CreateDevice / Reset).
 *
 * Works by patching game.exe's import table at load time; game.exe itself is not modified.
 * Settings: gwg_shim.ini next to game.exe (written with defaults on first run).
 */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <mmsystem.h>
#include <d3d8.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>

/* ================================================================== */
/* config / log                                                        */
/* ================================================================== */
static char g_dir[MAX_PATH];      /* game dir, with trailing '\' */
static char g_ini[MAX_PATH];
static char g_savedir[MAX_PATH];  /* with trailing '\' */
static FILE *g_log;
static char g_logpath[MAX_PATH];   /* gwg_shim.log */
static int  g_logjvs;
static int  g_crashlog;            /* [Debug] CrashLog: log crashes (and write gwg_crash.dmp) */
static volatile unsigned g_menu_in;   /* both players' input masks as last polled by the game (for the mode select) */
static int  g_windowed;
static int  g_winscale;
static int  g_sync;               /* [Video] SyncFrames: wait for the GPU after each Present */
static int  g_bufs = 1;           /* [Video] BackBuffers: most back buffers the game may use, 0 = leave its choice */
static int  g_rot;                /* [Video] Rotation: 0 = off, 90, 180 or 270 */
static int  g_keep = 1;           /* [Video] KeepAspect: with Windowed=0, a borderless window over the monitor and a picture that keeps its shape */
static int  g_pipe;               /* the game draws into an off-screen picture that Present turns and/or scales: Rotation, fullscreen with KeepAspect, or a sharp enlarged window */
static int  g_smooth;             /* [Video] Smoothing: filter the picture when it is scaled (0 = nearest pixel) */
static int  g_scan, g_scan_str = 50, g_scan_gap = 4, g_scan_thick = 2, g_scan_vert;   /* [Video] scanline overlay */
static UINT g_adapter;            /* D3D8 adapter (monitor) to use, 0 = primary */
static int  g_english;
static CRITICAL_SECTION g_logcs;

static void logf_(const char *fmt, ...)
{
    if (!g_log) return;
    EnterCriticalSection(&g_logcs);
    va_list ap; va_start(ap, fmt);
    vfprintf(g_log, fmt, ap); va_end(ap);
    fflush(g_log);
    LeaveCriticalSection(&g_logcs);
}

static int ini_int(const char *sec, const char *key, int def)
{
    return (int)GetPrivateProfileIntA(sec, key, def, g_ini);
}


/* ================================================================== */
/* crash log: where the game (or the shim) died, in gwg_shim.log      */
/* ================================================================== */
typedef struct { DWORD tid; EXCEPTION_POINTERS *ep; BOOL client; } GWG_MDEI;
typedef BOOL (WINAPI *PFN_MDWD)(HANDLE, DWORD, HANDLE, DWORD, const void *, const void *, const void *);

static void crash_where(const void *addr, char *out, size_t cap)
{
    HMODULE m = NULL;
    out[0] = 0;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)addr, &m) && m) {
        char path[MAX_PATH]; GetModuleFileNameA(m, path, sizeof path);
        const char *base = strrchr(path, '\\'); base = base ? base + 1 : path;
        snprintf(out, cap, "%s+%lX", base, (unsigned long)((const char *)addr - (const char *)m));
    }
}

static void crash_write_dump(EXCEPTION_POINTERS *ep)
{
    HMODULE dbg = LoadLibraryA("dbghelp.dll");
    PFN_MDWD wr = dbg ? (PFN_MDWD)GetProcAddress(dbg, "MiniDumpWriteDump") : NULL;
    if (!wr) return;
    char path[MAX_PATH]; snprintf(path, sizeof path, "%sgwg_crash.dmp", g_dir);
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    GWG_MDEI ei = { GetCurrentThreadId(), ep, FALSE };
    wr(GetCurrentProcess(), GetCurrentProcessId(), f, 0x40 | 0x1000, &ei, NULL, NULL);   /* normal + indirectly referenced memory + thread info */
    CloseHandle(f);
    logf_("crash dump written: %s\n", path);
}

static LONG crash_report(EXCEPTION_POINTERS *ep, const char *tag)
{
    static int total;
    const EXCEPTION_RECORD *er = ep->ExceptionRecord;
    const CONTEXT *c = ep->ContextRecord;
    const DWORD code = er->ExceptionCode;
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: case EXCEPTION_IN_PAGE_ERROR: case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION: case EXCEPTION_INT_DIVIDE_BY_ZERO: case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    case EXCEPTION_STACK_OVERFLOW: case EXCEPTION_DATATYPE_MISALIGNMENT: case 0xC0000374: case 0xC0000409: break;
    default: return EXCEPTION_CONTINUE_SEARCH;
    }
    if (total >= 500) return EXCEPTION_CONTINUE_SEARCH;
    if (tag[0] == 'E') {   /* first chance: the game may handle these itself, so log a given address only a few times */
        static const void *seen[64]; static int cnt[64]; int k = 0;
        while (k < 63 && seen[k] && seen[k] != er->ExceptionAddress) k++;
        if (!seen[k]) seen[k] = er->ExceptionAddress;
        if (cnt[k]++ >= 3) return EXCEPTION_CONTINUE_SEARCH;
    }
    total++;
    char where[MAX_PATH + 24];
    crash_where(er->ExceptionAddress, where, sizeof where);
    logf_("%s code=%08lX at %p (%s) tick=%lu", tag, (unsigned long)code, er->ExceptionAddress, where, (unsigned long)GetTickCount());
    if (code == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
        logf_(" %s of %p", er->ExceptionInformation[0] ? "write" : "read", (void *)er->ExceptionInformation[1]);
    logf_("\n  eax=%08lX ecx=%08lX edx=%08lX ebx=%08lX esp=%08lX ebp=%08lX esi=%08lX edi=%08lX\n",
          c->Eax, c->Ecx, c->Edx, c->Ebx, c->Esp, c->Ebp, c->Esi, c->Edi);
    logf_("  stack addresses inside modules:");
    const unsigned *sp = (const unsigned *)c->Esp;
    int shown = 0;
    for (int i = 0; i < 128 && shown < 24 && !IsBadReadPtr(sp + i, 4); i++) {
        char w[MAX_PATH + 24];
        crash_where((const void *)(uintptr_t)sp[i], w, sizeof w);
        if (w[0] && sp[i] > 0x10000) { logf_(" %s", w); shown++; }
    }
    logf_("\n");
    if (!IsBadReadPtr(er->ExceptionAddress, 16)) {
        const unsigned char *p = (const unsigned char *)er->ExceptionAddress;
        logf_("  code bytes:");
        for (int i = 0; i < 16; i++) logf_(" %02X", p[i]);
        logf_("\n");
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static LONG CALLBACK crash_veh(EXCEPTION_POINTERS *ep) { return crash_report(ep, "EXC"); }
static LONG WINAPI crash_uef(EXCEPTION_POINTERS *ep)
{
    if (!g_log) g_log = fopen(g_logpath, "w");   /* [Debug] Log=0: a real crash still leaves the log file */
    crash_report(ep, "UNHANDLED");
    logf_("unhandled exception: the process is going down\n");
    crash_write_dump(ep);
    return EXCEPTION_CONTINUE_SEARCH;
}

static const char DEFAULT_INI[] =
"; gwg_shim settings. Delete this file to restore defaults.\r\n"
"[Video]\r\n"
"; Windowed is on/off (0 or 1): 1 = window, 0 = fullscreen (see KeepAspect)\r\n"
"Windowed=1\r\n"
"\r\n"
"; KeepAspect is on/off (0 or 1) and only matters when Windowed=0. 1 (default) = fullscreen is a borderless window\r\n"
"; over the monitor and the picture keeps its shape, with black bars at the sides or at the top and bottom.\r\n"
"; 0 = the original exclusive fullscreen, where the monitor or the driver stretches the picture to fill the screen.\r\n"
"KeepAspect=1\r\n"
"\r\n"
"; window size multiplier for windowed mode\r\n"
"WindowScale=1\r\n"
"\r\n"
"; Smoothing is on/off (0 or 1): 1 = smooth the picture when it is scaled up, 0 (default) = sharp, hard-edged pixels.\r\n"
"; Sizes that are not a whole multiple of the game's picture give uneven pixels with 0. It has no effect on the\r\n"
"; exclusive fullscreen (Windowed=0, KeepAspect=0, Rotation=0), where the monitor or the driver does the scaling.\r\n"
"Smoothing=0\r\n"
"\r\n"
"; which monitor to use, fullscreen or windowed: 1 = primary, 2 = the next one, ...\r\n"
"; (numbered in Direct3D adapter order; the monitors found are listed in gwg_shim.log when Log=1)\r\n"
"Monitor=1\r\n"
"\r\n"
"; Input lag: BackBuffers (a number, not on/off) = the most back buffers the game may use (1 = no extra frame queued; 0 = leave\r\n"
"; the game's own choice).\r\n"
"BackBuffers=1\r\n"
"\r\n"
"; Input lag: SyncFrames is on/off (0 or 1; any other number counts as 1): 1 (default) waits for the GPU after every frame so the driver cannot queue\r\n"
"; frames ahead (lower lag, a little more CPU use).\r\n"
"SyncFrames=1\r\n"
"\r\n"
"; Rotation: 0 = off, 90 = turn the picture a quarter turn counter-clockwise (the game draws its\r\n"
"; vertical picture on its side, so 90 stands it upright on a normal landscape screen), 270 = the\r\n"
"; other way, 180 = upside down. The window follows the turned picture. With Windowed=0 and\r\n"
"; rotation on you get a borderless window covering the monitor, the picture centred in it.\r\n"
"Rotation=0\r\n"
"\r\n"
"; scanlines on/off (0 or 1): dark lines drawn over the picture just before it is shown\r\n"
"Scanlines=0\r\n"
"\r\n"
"; how dark the lines are, 0-100\r\n"
"ScanlineStrength=50\r\n"
"\r\n"
"; one line every this many pixels (2 or more) of the picture drawn on: the game's 640x480 frame, or the output with rotation\r\n"
"ScanlineSpacing=4\r\n"
"\r\n"
"; how many pixels thick each dark line is (1 up to ScanlineSpacing minus 1)\r\n"
"ScanlineThickness=2\r\n"
"\r\n"
"; ScanlineDirection is 0 or 1: 0 = lines run along the rows of what is drawn on, 1 = along its columns\r\n"
"ScanlineDirection=0\r\n"
"\r\n"
"[Pad]\r\n"
"; XInput (Xbox-style) pads, player 1 = first pad, player 2 = second.\r\n"
"; Values: A B X Y LB RB LT RT BACK START LS RS (empty = unused)\r\n"
"Shot=X\r\n"
"Bomb=A\r\n"
"RapidFire=Y\r\n"
"Start=START\r\n"
"Coin=LT\r\n"
"Service=RS\r\n"
"Test=LS\r\n"
"\r\n"
"; RapidFire (autofire): holding it taps Shot. Shot and Bomb take priority over it.\r\n"
"; AutofireRate = shots per second (1-30)\r\n"
"AutofireRate=15\r\n"
"\r\n"
"; left stick dead zone, 0-32767 (d-pad always works)\r\n"
"DeadZone=12000\r\n"
"\r\n"
"[Joystick]\r\n"
"; generic USB pads (DirectInput/WinMM). Button numbers start at 1, 0 = unused.\r\n"
"; Enabled is on/off (0 or 1): 0 (default) = off; an Xbox pad can get double input with it on.\r\n"
"Enabled=0\r\n"
"Shot=1\r\n"
"Bomb=2\r\n"
"RapidFire=3\r\n"
"Start=10\r\n"
"Coin=9\r\n"
"Service=0\r\n"
"Test=0\r\n"
"\r\n"
"[Keyboard]\r\n"
"; player 1, virtual-key codes in hex. Default: arrows, Z X C, 1 = start, 5 = coin,\r\n"
"; F1 = service, F2 = test menu\r\n"
"Up=26\r\nDown=28\r\nLeft=25\r\nRight=27\r\n"
"Shot=5A\r\nBomb=58\r\nRapidFire=43\r\n"
"Start=31\r\nCoin=35\r\n"
"Service=70\r\nTest=71\r\n"
"\r\n"
"[Debug]\r\n"
"; Log is on/off (0 or 1): 1 = write gwg_shim.log, 0 (default) = no log file (a crash still writes the log and gwg_crash.dmp)\r\n"
"Log=0\r\n"
"\r\n"
"; LogJVS is on/off (0 or 1): 1 = log every JVS packet to gwg_shim.log\r\n"
"LogJVS=0\r\n"
"\r\n"
"; CrashLog is on/off (0 or 1): 1 = log crashes (fault address, registers, call addresses) to gwg_shim.log and write gwg_crash.dmp\r\n"
"CrashLog=1\r\n"
"\r\n[Text]\r\n"
"; English is on/off (0 or 1): 1 = show the test/service menu in English, 0 = original Japanese\r\n"
"English=1\r\n";


/* ================================================================== */
/* input                                                               */
/* ================================================================== */
enum { IN_UP, IN_DOWN, IN_LEFT, IN_RIGHT, IN_SHOT, IN_BOMB, IN_B3,
       IN_START, IN_COIN, IN_SERVICE, IN_TEST, IN_COUNT };
static const char *IN_NAMES[IN_COUNT] = { "Up","Down","Left","Right","Shot","Bomb",
    "RapidFire","Start","Coin","Service","Test" };

typedef struct { WORD wButtons; BYTE bLT, bRT; SHORT sLX, sLY, sRX, sRY; } XPAD;
typedef struct { DWORD dwPacket; XPAD pad; } XSTATE;
typedef DWORD (WINAPI *XInputGetState_t)(DWORD, XSTATE *);
static XInputGetState_t pXInputGetState;

#define XB_UP    0x0001
#define XB_DOWN  0x0002
#define XB_LEFT  0x0004
#define XB_RIGHT 0x0008
#define XB_START 0x0010
#define XB_BACK  0x0020
#define XB_LS    0x0040
#define XB_RS    0x0080
#define XB_LB    0x0100
#define XB_RB    0x0200
#define XB_A     0x1000
#define XB_B     0x2000
#define XB_X     0x4000
#define XB_Y     0x8000
#define XB_LT    0x10000   /* pseudo bits for triggers */
#define XB_RT    0x20000

static int   g_afrate;              /* autofire shots per second (RapidFire) */
static DWORD g_xmap[IN_COUNT];     /* XInput mask per input */
static int   g_jmap[IN_COUNT];     /* WinMM button number (1-based) */
static int   g_kmap[IN_COUNT];     /* virtual key, player 1 only */
static int   g_dead;
static int   g_joyon;
static UINT  g_joyid[2] = { (UINT)-1, (UINT)-1 };
static DWORD g_joyscan;
static DWORD g_gamepid;

static DWORD xname(const char *s)
{
    static const struct { const char *n; DWORD m; } t[] = {
        {"A",XB_A},{"B",XB_B},{"X",XB_X},{"Y",XB_Y},{"LB",XB_LB},{"RB",XB_RB},
        {"LT",XB_LT},{"RT",XB_RT},{"BACK",XB_BACK},{"START",XB_START},{"LS",XB_LS},{"RS",XB_RS} };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++)
        if (!lstrcmpiA(s, t[i].n)) return t[i].m;
    return 0;
}

/* RapidFire was called Button3 in earlier ini files: an ini that still has the old key keeps working */
static void ini_value(const char *sec, int in, const char *def, char *buf, DWORD n)
{
    GetPrivateProfileStringA(sec, IN_NAMES[in], "\x01", buf, n, g_ini);
    if (buf[0] == '\x01') GetPrivateProfileStringA(sec, in == IN_B3 ? "Button3" : IN_NAMES[in], def, buf, n, g_ini);
}

static void load_input_config(void)
{
    char buf[32];
    for (int i = IN_SHOT; i < IN_COUNT; i++) {
        ini_value("Pad", i, "", buf, sizeof buf);
        g_xmap[i] = xname(buf);
        ini_value("Joystick", i, "0", buf, sizeof buf);
        g_jmap[i] = atoi(buf);
    }
    for (int i = 0; i < IN_COUNT; i++) {
        ini_value("Keyboard", i, "0", buf, sizeof buf);
        g_kmap[i] = (int)strtol(buf, NULL, 16);
    }
    g_dead  = ini_int("Pad", "DeadZone", 12000);
    g_afrate = ini_int("Pad", "AutofireRate", 15);
    if (g_afrate < 1) g_afrate = 1;
    if (g_afrate > 30) g_afrate = 30;
    g_joyon = ini_int("Joystick", "Enabled", 0);

    HMODULE x = LoadLibraryA("xinput1_4.dll");
    if (!x) x = LoadLibraryA("xinput1_3.dll");
    if (!x) x = LoadLibraryA("xinput9_1_0.dll");
    if (x) pXInputGetState = (XInputGetState_t)GetProcAddress(x, "XInputGetState");
    logf_("xinput: %s\n", pXInputGetState ? "available" : "not available");
}

static void scan_joysticks(void)
{
    UINT n = joyGetNumDevs(), found = 0;
    g_joyid[0] = g_joyid[1] = (UINT)-1;
    for (UINT id = 0; id < n && found < 2; id++) {
        JOYINFOEX ji; memset(&ji, 0, sizeof ji);
        ji.dwSize = sizeof ji; ji.dwFlags = JOY_RETURNALL;
        if (joyGetPosEx(id, &ji) == JOYERR_NOERROR) g_joyid[found++] = id;
    }
}

static int game_has_focus(void)
{
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (fg) GetWindowThreadProcessId(fg, &pid);
    return pid == g_gamepid;
}

/* player 0/1 -> bitmask of (1 << IN_*) */
static unsigned read_player(int p)
{
    unsigned m = 0;

    if (pXInputGetState) {
        XSTATE st;
        if (pXInputGetState((DWORD)p, &st) == 0) {
            DWORD b = st.pad.wButtons;
            if (st.pad.bLT > 100) b |= XB_LT;
            if (st.pad.bRT > 100) b |= XB_RT;
            if ((b & XB_UP)    || st.pad.sLY >  g_dead) m |= 1u << IN_UP;
            if ((b & XB_DOWN)  || st.pad.sLY < -g_dead) m |= 1u << IN_DOWN;
            if ((b & XB_LEFT)  || st.pad.sLX < -g_dead) m |= 1u << IN_LEFT;
            if ((b & XB_RIGHT) || st.pad.sLX >  g_dead) m |= 1u << IN_RIGHT;
            for (int i = IN_SHOT; i < IN_COUNT; i++)
                if (g_xmap[i] && (b & g_xmap[i])) m |= 1u << i;
        }
    }

    if (g_joyon && g_joyid[p] != (UINT)-1) {
        JOYINFOEX ji; memset(&ji, 0, sizeof ji);
        ji.dwSize = sizeof ji; ji.dwFlags = JOY_RETURNALL;
        if (joyGetPosEx(g_joyid[p], &ji) == JOYERR_NOERROR) {
            /* axes are 0..65535, centre 32767 */
            if (ji.dwYpos < 16384) m |= 1u << IN_UP;
            if (ji.dwYpos > 49151) m |= 1u << IN_DOWN;
            if (ji.dwXpos < 16384) m |= 1u << IN_LEFT;
            if (ji.dwXpos > 49151) m |= 1u << IN_RIGHT;
            if (ji.dwPOV != JOY_POVCENTERED && ji.dwPOV <= 36000) {
                DWORD a = ji.dwPOV;
                if (a >= 31500 || a <= 4500)  m |= 1u << IN_UP;
                if (a >= 4500  && a <= 13500) m |= 1u << IN_RIGHT;
                if (a >= 13500 && a <= 22500) m |= 1u << IN_DOWN;
                if (a >= 22500 && a <= 31500) m |= 1u << IN_LEFT;
            }
            for (int i = IN_SHOT; i < IN_COUNT; i++)
                if (g_jmap[i] > 0 && g_jmap[i] <= 32 && (ji.dwButtons & (1u << (g_jmap[i] - 1))))
                    m |= 1u << i;
        }
    }

    if (p == 0 && game_has_focus()) {
        for (int i = 0; i < IN_COUNT; i++)
            if (g_kmap[i] && (GetAsyncKeyState(g_kmap[i]) & 0x8000)) m |= 1u << i;
    }
    return m;
}

/* RapidFire (formerly Button3) = autofire. The game has no use for it, so it is never sent; while it is held
 * Shot is pressed and released g_afrate times a second. Priority: a held Shot gives steady
 * fire, and a held Bomb suspends autofire, so Shot and Bomb always win over RapidFire. */
static unsigned autofire(int p, unsigned m)
{
    static LARGE_INTEGER start[2], freq;
    static int active[2];
    unsigned b3 = m & (1u << IN_B3);
    m &= ~(1u << IN_B3);
    if (!b3 || (m & ((1u << IN_SHOT) | (1u << IN_BOMB)))) { active[p] = 0; return m; }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    if (!active[p]) { active[p] = 1; start[p] = now; }   /* first shot fires at once */
    /* phase within one press+release cycle; pressed for the first half */
    LONGLONG cycle = freq.QuadPart / g_afrate;
    if ((now.QuadPart - start[p].QuadPart) % cycle < cycle / 2) m |= 1u << IN_SHOT;
    return m;
}

/* ================================================================== */
/* JVS I/O board emulation                                             */
/* ================================================================== */
#define FAKE_COM ((HANDLE)(ULONG_PTR)0x4A565331)   /* "JVS1" */

static CRITICAL_SECTION g_jvscs;
static BYTE  g_addr;              /* 0 = not addressed */
static BYTE  g_rx[1024];          /* bytes waiting for the game to read */
static int   g_rxlen, g_rxpos;
static BYTE  g_last[512];         /* last reply, for 2F retransmit */
static int   g_lastlen;
static int   g_coins[2];
static int   g_coinprev[2];

static const char JVS_ID[] = "SEGA ENTERPRISES,LTD.;I/O BD JVS;837-13551;Ver1.00";

static void dump(const char *tag, const BYTE *b, int n)
{
    if (!g_logjvs) return;
    char line[1600]; int o = 0;
    for (int i = 0; i < n && o < (int)sizeof line - 4; i++) o += sprintf(line + o, "%02X ", b[i]);
    line[o] = 0;
    logf_("%s %s\n", tag, line);
}

/* append one raw byte to the reply, escaping E0/D0 */
static void put_esc(BYTE *out, int *n, BYTE v)
{
    if (v == 0xE0 || v == 0xD0) { out[(*n)++] = 0xD0; out[(*n)++] = (BYTE)(v - 1); }
    else out[(*n)++] = v;
}

static void send_reply(const BYTE *payload, int plen)   /* payload = status + reports */
{
    BYTE out[600]; int n = 0;
    BYTE sum = 0;
    out[n++] = 0xE0;
    put_esc(out, &n, 0x00);                 sum += 0x00;
    put_esc(out, &n, (BYTE)(plen + 1));     sum += (BYTE)(plen + 1);
    for (int i = 0; i < plen; i++) { put_esc(out, &n, payload[i]); sum += payload[i]; }
    put_esc(out, &n, sum);

    memcpy(g_last, out, n); g_lastlen = n;
    if (g_rxlen + n <= (int)sizeof g_rx) { memcpy(g_rx + g_rxlen, out, n); g_rxlen += n; }
    dump("<<", out, n);
}

static void poll_coins(unsigned p0, unsigned p1)
{
    unsigned c[2] = { p0 & (1u << IN_COIN), p1 & (1u << IN_COIN) };
    for (int i = 0; i < 2; i++) {
        if (c[i] && !g_coinprev[i] && g_coins[i] < 0x3FFF) g_coins[i]++;
        g_coinprev[i] = c[i] != 0;
    }
}

/* JVS player byte layout (standard):
 *  byte0: 7 start, 6 service, 5 up, 4 down, 3 left, 2 right, 1 push1, 0 push2
 *  byte1: 7 push3, 6 push4, 5 push5, 4 push6, ...
 * system byte: 7 test */
static void player_bytes(unsigned m, BYTE *b0, BYTE *b1)
{
    BYTE a = 0, b = 0;
    if (m & (1u << IN_START))   a |= 0x80;
    if (m & (1u << IN_SERVICE)) a |= 0x40;
    if (m & (1u << IN_UP))      a |= 0x20;
    if (m & (1u << IN_DOWN))    a |= 0x10;
    if (m & (1u << IN_LEFT))    a |= 0x08;
    if (m & (1u << IN_RIGHT))   a |= 0x04;
    if (m & (1u << IN_SHOT))    a |= 0x02;
    if (m & (1u << IN_BOMB))    a |= 0x01;
    if (m & (1u << IN_B3))      b |= 0x80;
    *b0 = a; *b1 = b;
}

/* handle one complete, unescaped request: node, len, data[len-1] (checksum already verified) */
static void jvs_request(BYTE node, const BYTE *d, int n)
{
    BYTE rep[512]; int r = 0;
    int i = 0;

    /* Node 0: Type X-specific commands to the board itself (not standard JVS).
     * game.exe 0x51f8c0 expects a bare report 01 for 04 and 05 (05 takes 2 bytes,
     * e.g. 05 03 E8). Without a reply the game shows "I/O ERROR". */
    if (node == 0x00) {
        rep[r++] = 0x01;
        while (i < n) {
            BYTE cmd = d[i++];
            if (cmd == 0x05) i += 2;
            else if (cmd != 0x04) logf_("jvs: node 0 command %02X (unhandled args)\n", cmd);
            rep[r++] = 0x01;
            if (cmd != 0x04 && cmd != 0x05) break;
        }
        send_reply(rep, r);
        return;
    }

    if (node != 0xFF && (g_addr == 0 || node != g_addr)) return;   /* not for us */

    rep[r++] = 0x01;     /* status: normal */

    if (GetTickCount() - g_joyscan > 3000) { scan_joysticks(); g_joyscan = GetTickCount(); }
    unsigned p0 = autofire(0, read_player(0)), p1 = autofire(1, read_player(1));
    poll_coins(p0, p1);

    while (i < n) {
        BYTE cmd = d[i++];
        switch (cmd) {
        case 0xF0:                               /* reset (arg D9) */
            i++;
            g_addr = 0;
            logf_("jvs: reset\n");
            return;                              /* no reply */
        case 0xF1:                               /* set address */
            g_addr = d[i++];
            logf_("jvs: address %d\n", g_addr);
            rep[r++] = 0x01;
            break;
        case 0xF2:                               /* comm method change */
            i++; rep[r++] = 0x01; break;
        case 0x10: {                             /* ID */
            rep[r++] = 0x01;
            memcpy(rep + r, JVS_ID, sizeof JVS_ID); r += sizeof JVS_ID;
            break; }
        case 0x11: rep[r++] = 0x01; rep[r++] = 0x13; break;   /* command rev 1.3 */
        case 0x12: rep[r++] = 0x01; rep[r++] = 0x30; break;   /* JVS rev 3.0 */
        case 0x13: rep[r++] = 0x01; rep[r++] = 0x10; break;   /* comm ver 1.0 */
        case 0x14: {                                          /* features */
            static const BYTE f[] = {
                0x01, 2, 13, 0,    /* switches: 2 players, 13 buttons */
                0x02, 2, 0, 0,     /* coins: 2 slots */
                0x03, 8, 10, 0,    /* analog: 8 ch, 10 bit */
                0x12, 6, 0, 0,     /* general-purpose outputs */
                0x00 };
            rep[r++] = 0x01;
            memcpy(rep + r, f, sizeof f); r += sizeof f;
            break; }
        case 0x15:                               /* main board ID string */
            while (i < n && d[i]) i++;
            i++;
            rep[r++] = 0x01;
            break;
        case 0x20: {                             /* switch inputs */
            int players = d[i++], bytes = d[i++];
            BYTE b0, b1;
            rep[r++] = 0x01;
            rep[r++] = ((p0 | p1) & (1u << IN_TEST)) ? 0x80 : 0x00;
            g_menu_in = p0 | p1;
            for (int p = 0; p < players; p++) {
                player_bytes(p == 0 ? p0 : (p == 1 ? p1 : 0), &b0, &b1);
                for (int k = 0; k < bytes; k++) rep[r++] = k == 0 ? b0 : (k == 1 ? b1 : 0);
            }
            break; }
        case 0x21: {                             /* coins */
            int slots = d[i++];
            rep[r++] = 0x01;
            for (int s = 0; s < slots; s++) {
                int c = s < 2 ? g_coins[s] : 0;
                rep[r++] = (BYTE)((c >> 8) & 0x3F);
                rep[r++] = (BYTE)(c & 0xFF);
            }
            break; }
        case 0x22: {                             /* analog */
            int ch = d[i++];
            rep[r++] = 0x01;
            for (int k = 0; k < ch; k++) { rep[r++] = 0x80; rep[r++] = 0x00; }
            break; }
        case 0x2F:                               /* retransmit last reply */
            if (g_lastlen && g_rxlen + g_lastlen <= (int)sizeof g_rx) {
                memcpy(g_rx + g_rxlen, g_last, g_lastlen); g_rxlen += g_lastlen;
            }
            return;
        case 0x30: {                             /* decrease coins */
            int s = d[i] - 1, amt = (d[i + 1] << 8) | d[i + 2];
            i += 3;
            if (s >= 0 && s < 2) { g_coins[s] -= amt; if (g_coins[s] < 0) g_coins[s] = 0; }
            rep[r++] = 0x01;
            break; }
        case 0x31: {                             /* increase coins */
            int s = d[i] - 1, amt = (d[i + 1] << 8) | d[i + 2];
            i += 3;
            if (s >= 0 && s < 2) g_coins[s] += amt;
            rep[r++] = 0x01;
            break; }
        case 0x32: {                             /* general-purpose output */
            int cnt = d[i++]; i += cnt;
            rep[r++] = 0x01;
            break; }
        case 0x37: i += 1; rep[r++] = 0x01; break;      /* GPO bit */
        case 0x38: i += 2; rep[r++] = 0x01; break;      /* GPO byte */
        default:
            logf_("jvs: unknown command %02X (node %02X) — stopping parse\n", cmd, node);
            rep[r++] = 0x02;                     /* report: parameter error */
            i = n;
            break;
        }
    }
    send_reply(rep, r);
}

/* game -> board: raw bytes as written to COM2 */
static void jvs_write(const BYTE *b, DWORD len)
{
    static BYTE pkt[600]; static int plen = 0, inpkt = 0, esc = 0;
    dump(">>", b, (int)len);
    for (DWORD k = 0; k < len; k++) {
        BYTE v = b[k];
        if (v == 0xE0) { inpkt = 1; plen = 0; esc = 0; continue; }
        if (!inpkt) continue;
        if (v == 0xD0) { esc = 1; continue; }
        if (esc) { v++; esc = 0; }
        if (plen < (int)sizeof pkt) pkt[plen++] = v;
        /* pkt: node, len, data..., sum   (len counts data + sum) */
        if (plen >= 2 && plen == pkt[1] + 2) {
            BYTE sum = 0;
            for (int i = 0; i < plen - 1; i++) sum += pkt[i];
            if (sum == pkt[plen - 1]) jvs_request(pkt[0], pkt + 2, pkt[1] - 1);
            else logf_("jvs: bad checksum\n");
            inpkt = 0;
        }
    }
}

/* ================================================================== */
/* kernel32 hooks                                                      */
/* ================================================================== */
static HANDLE (WINAPI *oCreateFileA)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
static BOOL   (WINAPI *oWriteFile)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
static BOOL   (WINAPI *oReadFile)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
static BOOL   (WINAPI *oCloseHandle)(HANDLE);
static HANDLE (WINAPI *oFindFirstFileA)(LPCSTR, LPWIN32_FIND_DATAA);
static UINT   (WINAPI *oGetDriveTypeA)(LPCSTR);
static IDirect3D8 *(WINAPI *oDirect3DCreate8)(UINT);

/* a file directly in the root of D: (the arcade's save drive), e.g. d:\YOKUSHIN.config.
 * Deeper paths are left alone: the game folder itself may live on a D: drive. */
static int is_dpath(const char *p)
{
    return p && (p[0] == 'd' || p[0] == 'D') && p[1] == ':' && (p[2] == '\\' || p[2] == '/')
        && p[3] && !strpbrk(p + 3, "\\/");
}

static const char *redirect(const char *p, char *buf)
{
    if (!is_dpath(p)) return p;
    snprintf(buf, MAX_PATH, "%s%s", g_savedir, p + 3);
    return buf;
}

static int is_com2(const char *p)
{
    if (!p) return 0;
    const char *s = p;
    if (!strncmp(s, "\\\\.\\", 4)) s += 4;
    return !lstrcmpiA(s, "COM2");
}

static HANDLE WINAPI hCreateFileA(LPCSTR name, DWORD acc, DWORD share, LPSECURITY_ATTRIBUTES sa,
                                  DWORD disp, DWORD flags, HANDLE tmpl)
{
    if (is_com2(name)) {
        logf_("CreateFileA(%s) -> emulated JVS board\n", name);
        EnterCriticalSection(&g_jvscs);
        g_addr = 0; g_rxlen = g_rxpos = 0;
        LeaveCriticalSection(&g_jvscs);
        return FAKE_COM;
    }
    char buf[MAX_PATH];
    const char *p = redirect(name, buf);
    HANDLE h = oCreateFileA(p, acc, share, sa, disp, flags, tmpl);
    if (p != name || h == INVALID_HANDLE_VALUE)
        logf_("CreateFileA(%s%s%s) -> %s\n", name, p != name ? " => " : "", p != name ? p : "",
              h == INVALID_HANDLE_VALUE ? "FAILED" : "ok");
    return h;
}

static HANDLE WINAPI hFindFirstFileA(LPCSTR name, LPWIN32_FIND_DATAA fd)
{
    char buf[MAX_PATH];
    return oFindFirstFileA(redirect(name, buf), fd);
}

static UINT WINAPI hGetDriveTypeA(LPCSTR root)
{
    if (root && (root[0] == 'd' || root[0] == 'D') && root[1] == ':' &&
        (!root[2] || ((root[2] == '\\' || root[2] == '/') && !root[3])))
        return DRIVE_FIXED;
    return oGetDriveTypeA(root);
}

static BOOL WINAPI hWriteFile(HANDLE h, LPCVOID b, DWORD n, LPDWORD w, LPOVERLAPPED ov)
{
    if (h != FAKE_COM) return oWriteFile(h, b, n, w, ov);
    EnterCriticalSection(&g_jvscs);
    jvs_write((const BYTE *)b, n);
    LeaveCriticalSection(&g_jvscs);
    if (w) *w = n;
    return TRUE;
}

static BOOL WINAPI hReadFile(HANDLE h, LPVOID b, DWORD n, LPDWORD rd, LPOVERLAPPED ov)
{
    if (h != FAKE_COM) return oReadFile(h, b, n, rd, ov);
    EnterCriticalSection(&g_jvscs);
    int avail = g_rxlen - g_rxpos;
    int take = avail < (int)n ? avail : (int)n;
    if (take > 0) memcpy(b, g_rx + g_rxpos, take);
    g_rxpos += take;
    if (g_rxpos >= g_rxlen) g_rxpos = g_rxlen = 0;
    LeaveCriticalSection(&g_jvscs);
    if (take == 0) Sleep(2);     /* behave like a short serial timeout */
    if (rd) *rd = (DWORD)take;
    return TRUE;
}

static BOOL WINAPI hCloseHandle(HANDLE h)
{
    if (h == FAKE_COM) { logf_("JVS port closed\n"); return TRUE; }
    return oCloseHandle(h);
}

static BOOL WINAPI hSetupComm(HANDLE h, DWORD a, DWORD b) { (void)h; (void)a; (void)b; return TRUE; }
static BOOL WINAPI hGetCommState(HANDLE h, LPDCB d)
{
    (void)h; memset(d, 0, sizeof *d); d->DCBlength = sizeof *d;
    d->BaudRate = 115200; d->ByteSize = 8; return TRUE;
}
static BOOL WINAPI hSetCommState(HANDLE h, LPDCB d) { (void)h; (void)d; return TRUE; }
static BOOL WINAPI hSetCommMask(HANDLE h, DWORD m) { (void)h; (void)m; return TRUE; }
static BOOL WINAPI hGetCommTimeouts(HANDLE h, LPCOMMTIMEOUTS t) { (void)h; memset(t, 0, sizeof *t); return TRUE; }
static BOOL WINAPI hSetCommTimeouts(HANDLE h, LPCOMMTIMEOUTS t) { (void)h; (void)t; return TRUE; }
static BOOL WINAPI hEscapeCommFunction(HANDLE h, DWORD f) { (void)h; (void)f; return TRUE; }
static BOOL WINAPI hGetCommModemStatus(HANDLE h, LPDWORD st)
{
    (void)h;
    /* CTS = JVS sense line: high once our board has an address */
    EnterCriticalSection(&g_jvscs);
    *st = g_addr ? MS_CTS_ON : 0;
    LeaveCriticalSection(&g_jvscs);
    return TRUE;
}
static BOOL WINAPI hClearCommError(HANDLE h, LPDWORD err, LPCOMSTAT cs)
{
    (void)h;
    if (err) *err = 0;
    if (cs) {
        memset(cs, 0, sizeof *cs);
        EnterCriticalSection(&g_jvscs);
        cs->cbInQue = (DWORD)(g_rxlen - g_rxpos);
        LeaveCriticalSection(&g_jvscs);
    }
    return TRUE;
}

/* ================================================================== */
/* Direct3D 8 windowed mode                                            */
/* ================================================================== */
typedef HRESULT (STDMETHODCALLTYPE *CreateDevice_t)(IDirect3D8 *, UINT, D3DDEVTYPE, HWND, DWORD,
                                                    D3DPRESENT_PARAMETERS *, IDirect3DDevice8 **);
typedef HRESULT (STDMETHODCALLTYPE *Reset_t)(IDirect3DDevice8 *, D3DPRESENT_PARAMETERS *);
#define AD(a) ((a) == D3DADAPTER_DEFAULT ? g_adapter : (a))   /* the game asks for the default adapter; use the chosen monitor */
static CreateDevice_t oCreateDevice;
static Reset_t oReset;
static IDirect3D8 *g_d3d;

static void patch_ptr(void **slot, void *val)
{
    DWORD old;
    VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old);
    *slot = val;
    VirtualProtect(slot, sizeof(void *), old, &old);
}

/* The game picks a 16-bit (R5G6B5) mode. Windows 10+ hides 16-bit modes unless the
 * DWM8And16BitMitigation compat layer is set, and then the game's mode search finds
 * nothing and asks for a 32767x32767 back buffer. So: list every real mode in both
 * 32-bit and 16-bit form, and always create the device with the 32-bit desktop format. */
typedef UINT    (STDMETHODCALLTYPE *GetAdapterModeCount_t)(IDirect3D8 *, UINT);
typedef HRESULT (STDMETHODCALLTYPE *EnumAdapterModes_t)(IDirect3D8 *, UINT, UINT, D3DDISPLAYMODE *);
static GetAdapterModeCount_t oGetAdapterModeCount;
static EnumAdapterModes_t oEnumAdapterModes;

static UINT STDMETHODCALLTYPE hGetAdapterModeCount(IDirect3D8 *d, UINT ad)
{
    return oGetAdapterModeCount(d, AD(ad)) * 2;
}

static HRESULT STDMETHODCALLTYPE hEnumAdapterModes(IDirect3D8 *d, UINT ad, UINT mode, D3DDISPLAYMODE *dm)
{
    UINT real = oGetAdapterModeCount(d, AD(ad));
    if (!real) return D3DERR_INVALIDCALL;
    HRESULT hr = oEnumAdapterModes(d, AD(ad), mode % real, dm);
    if (SUCCEEDED(hr) && mode >= real) dm->Format = D3DFMT_R5G6B5;
    return hr;
}

/* Monitor selection: the game always asks for the default adapter; send every adapter-taking call to the chosen one. */
typedef HRESULT (STDMETHODCALLTYPE *GetAdapterIdentifier_t)(IDirect3D8 *, UINT, DWORD, D3DADAPTER_IDENTIFIER8 *);
typedef HRESULT (STDMETHODCALLTYPE *GetAdapterDisplayMode_t)(IDirect3D8 *, UINT, D3DDISPLAYMODE *);
typedef HRESULT (STDMETHODCALLTYPE *CheckDeviceType_t)(IDirect3D8 *, UINT, D3DDEVTYPE, D3DFORMAT, D3DFORMAT, BOOL);
typedef HRESULT (STDMETHODCALLTYPE *CheckDeviceFormat_t)(IDirect3D8 *, UINT, D3DDEVTYPE, D3DFORMAT, DWORD, D3DRESOURCETYPE, D3DFORMAT);
typedef HRESULT (STDMETHODCALLTYPE *CheckDeviceMultiSampleType_t)(IDirect3D8 *, UINT, D3DDEVTYPE, D3DFORMAT, BOOL, D3DMULTISAMPLE_TYPE);
typedef HRESULT (STDMETHODCALLTYPE *CheckDepthStencilMatch_t)(IDirect3D8 *, UINT, D3DDEVTYPE, D3DFORMAT, D3DFORMAT, D3DFORMAT);
typedef HRESULT (STDMETHODCALLTYPE *GetDeviceCaps_t)(IDirect3D8 *, UINT, D3DDEVTYPE, D3DCAPS8 *);
static GetAdapterIdentifier_t oGetAdapterIdentifier;
static GetAdapterDisplayMode_t oGetAdapterDisplayMode;
static CheckDeviceType_t oCheckDeviceType;
static CheckDeviceFormat_t oCheckDeviceFormat;
static CheckDeviceMultiSampleType_t oCheckDeviceMultiSampleType;
static CheckDepthStencilMatch_t oCheckDepthStencilMatch;
static GetDeviceCaps_t oGetDeviceCaps;
static HRESULT STDMETHODCALLTYPE hGetAdapterIdentifier(IDirect3D8 *d, UINT ad, DWORD f, D3DADAPTER_IDENTIFIER8 *i) { return oGetAdapterIdentifier(d, AD(ad), f, i); }
static HRESULT STDMETHODCALLTYPE hGetAdapterDisplayMode(IDirect3D8 *d, UINT ad, D3DDISPLAYMODE *m) { return oGetAdapterDisplayMode(d, AD(ad), m); }
static HRESULT STDMETHODCALLTYPE hCheckDeviceType(IDirect3D8 *d, UINT ad, D3DDEVTYPE t, D3DFORMAT a, D3DFORMAT b, BOOL w) { return oCheckDeviceType(d, AD(ad), t, a, b, w); }
static HRESULT STDMETHODCALLTYPE hCheckDeviceFormat(IDirect3D8 *d, UINT ad, D3DDEVTYPE t, D3DFORMAT a, DWORD u, D3DRESOURCETYPE r, D3DFORMAT c) { return oCheckDeviceFormat(d, AD(ad), t, a, u, r, c); }
static HRESULT STDMETHODCALLTYPE hCheckDeviceMultiSampleType(IDirect3D8 *d, UINT ad, D3DDEVTYPE t, D3DFORMAT f, BOOL w, D3DMULTISAMPLE_TYPE m) { return oCheckDeviceMultiSampleType(d, AD(ad), t, f, w, m); }
static HRESULT STDMETHODCALLTYPE hCheckDepthStencilMatch(IDirect3D8 *d, UINT ad, D3DDEVTYPE t, D3DFORMAT a, D3DFORMAT r, D3DFORMAT s) { return oCheckDepthStencilMatch(d, AD(ad), t, a, r, s); }
static HRESULT STDMETHODCALLTYPE hGetDeviceCaps(IDirect3D8 *d, UINT ad, D3DDEVTYPE t, D3DCAPS8 *c) { return oGetDeviceCaps(d, AD(ad), t, c); }

/* Pick the adapter from [Video] Monitor and list what is available. */
static void choose_monitor(IDirect3D8 *d)
{
    UINT n = IDirect3D8_GetAdapterCount(d);
    for (UINT i = 0; i < n; i++) {
        D3DADAPTER_IDENTIFIER8 id; MONITORINFO mi = { sizeof mi };
        HMONITOR hm = IDirect3D8_GetAdapterMonitor(d, i);
        if (SUCCEEDED(IDirect3D8_GetAdapterIdentifier(d, i, 0, &id)) && hm && GetMonitorInfoA(hm, &mi))
            logf_("d3d: monitor %u = %s, %ldx%ld at (%ld,%ld)%s\n", i + 1, id.Description,
                  mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                  mi.rcMonitor.left, mi.rcMonitor.top, (mi.dwFlags & MONITORINFOF_PRIMARY) ? " (primary)" : "");
    }
    int want = ini_int("Video", "Monitor", 1);
    if (want < 1 || (UINT)want > n) {
        logf_("d3d: Monitor=%d is not available (%u found), using monitor 1\n", want, n);
        want = 1;
    }
    g_adapter = (UINT)(want - 1);
    logf_("d3d: using monitor %u\n", g_adapter + 1);
}

static void fix_format(D3DPRESENT_PARAMETERS *pp)
{
    D3DDISPLAYMODE dm;
    if (g_d3d && SUCCEEDED(IDirect3D8_GetAdapterDisplayMode(g_d3d, g_adapter, &dm)))
        pp->BackBufferFormat = dm.Format;
    else
        pp->BackBufferFormat = D3DFMT_X8R8G8B8;
}

static void make_windowed(D3DPRESENT_PARAMETERS *pp, HWND wnd)
{
    fix_format(pp);
    if (g_bufs && pp->BackBufferCount > (UINT)g_bufs) {
        logf_("d3d: back buffers %u -> %d\n", pp->BackBufferCount, g_bufs);
        pp->BackBufferCount = (UINT)g_bufs;
    }
    if (!g_windowed && !g_pipe) return;                          // the original exclusive fullscreen (KeepAspect=0, no rotation)
    int w = pp->BackBufferWidth ? (int)pp->BackBufferWidth : 640;
    int h = pp->BackBufferHeight ? (int)pp->BackBufferHeight : 480;
    const int s = g_winscale > 0 ? g_winscale : 1;
    int cw = w * s, ch = h * s;                                  // the window's client size
    RECT mon = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    MONITORINFO mi = { sizeof mi };
    HMONITOR hm = g_d3d ? IDirect3D8_GetAdapterMonitor(g_d3d, g_adapter) : NULL;
    if (hm && GetMonitorInfoA(hm, &mi)) mon = mi.rcMonitor;
    const int borderless = g_pipe && !g_windowed;                // "fullscreen" with rotation or KeepAspect: a borderless window over the monitor
    if (g_pipe) {
        // the game keeps drawing w x h into an off-screen target; the real back buffer is the turned picture's size (or the monitor's)
        if (g_rot == 90 || g_rot == 270) { cw = h * s; ch = w * s; }
        if (borderless) { cw = mon.right - mon.left; ch = mon.bottom - mon.top; }
        pp->BackBufferWidth = (UINT)cw; pp->BackBufferHeight = (UINT)ch;
        pp->EnableAutoDepthStencil = FALSE;                      // one depth buffer big enough for both passes is made separately
        pp->MultiSampleType = D3DMULTISAMPLE_NONE;
    }
    pp->Windowed = TRUE;
    pp->FullScreen_RefreshRateInHz = 0;
    pp->FullScreen_PresentationInterval = 0;
    if (pp->SwapEffect == D3DSWAPEFFECT_FLIP) pp->SwapEffect = D3DSWAPEFFECT_DISCARD;

    if (wnd) {
        if (borderless) {
            SetWindowLongA(wnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
            SetWindowLongA(wnd, GWL_EXSTYLE, 0);
            SetWindowPos(wnd, HWND_TOP, mon.left, mon.top, cw, ch, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        } else {
            RECT rc = { 0, 0, cw, ch };
            LONG style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE;
            SetWindowLongA(wnd, GWL_STYLE, style);
            SetWindowLongA(wnd, GWL_EXSTYLE, 0);
            AdjustWindowRect(&rc, (DWORD)style, FALSE);
            int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
            int x = mon.left + ((mon.right - mon.left) - ww) / 2, y = mon.top + ((mon.bottom - mon.top) - wh) / 2;
            if (x < mon.left) x = mon.left;
            if (y < mon.top) y = mon.top;
            SetWindowPos(wnd, HWND_NOTOPMOST, x, y, ww, wh, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        }
        SetWindowTextA(wnd, "Giga Wing Generations");
    }
    logf_("d3d: %s %dx%d client, game %dx%d (x%d, rotation %d)\n", borderless ? "borderless" : "windowed", cw, ch, w, h, g_winscale, g_rot);
}

/* ---- scanlines -------------------------------------------------------------------------------------------------- */
/* Thin dark alpha-blended strips drawn over a finished frame with the fixed-function pipeline. */
typedef HRESULT (STDMETHODCALLTYPE *Present_t)(IDirect3DDevice8 *, const RECT *, const RECT *, HWND, const RGNDATA *);
typedef HRESULT (STDMETHODCALLTYPE *GetBackBuffer_t)(IDirect3DDevice8 *, UINT, D3DBACKBUFFER_TYPE, IDirect3DSurface8 **);
static Present_t oPresent;
static GetBackBuffer_t oGetBackBuffer;

typedef struct { float x, y, z, rhw; DWORD color; } SLVERT;
typedef struct { float x, y, z, rhw, u, v; } RTVERT;
#define SL_FVF       (D3DFVF_XYZRHW | D3DFVF_DIFFUSE)
#define RT_FVF       (D3DFVF_XYZRHW | D3DFVF_TEX1)
#define SL_MAX_LINES 2048

/* Draws the strips over a W x H target (current render target and viewport), inside the caller's scene and state block. */
static void scan_draw(IDirect3DDevice8 *dev, UINT W, UINT H)
{
    static SLVERT v[SL_MAX_LINES * 6];
    const float fw = (float)W, fh = (float)H;
    const DWORD col = D3DCOLOR_ARGB((DWORD)((g_scan_str * 255 + 50) / 100), 0, 0, 0);
    int len = g_scan_vert ? (int)W : (int)H, n = 0;
    if (len > 4096) len = 4096;
    const float th = (float)g_scan_thick;
    for (int p = g_scan_gap - g_scan_thick; p < len; p += g_scan_gap) {   // each period is bright rows first, then g_scan_thick dark ones
        float x0 = -0.5f, x1 = fw - 0.5f, y0 = (float)p - 0.5f, y1 = (float)p + th - 0.5f;     // pixel centres sit on whole numbers
        if (g_scan_vert) { x0 = (float)p - 0.5f; x1 = (float)p + th - 0.5f; y0 = -0.5f; y1 = fh - 0.5f; }
        const SLVERT q[6] = { { x0, y0, 0, 1, col }, { x1, y0, 0, 1, col }, { x0, y1, 0, 1, col },
                              { x1, y0, 0, 1, col }, { x1, y1, 0, 1, col }, { x0, y1, 0, 1, col } };
        memcpy(&v[n], q, sizeof q);
        n += 6;
    }
    if (!n) return;
    IDirect3DDevice8_SetVertexShader(dev, SL_FVF);
    IDirect3DDevice8_SetPixelShader(dev, 0);
    IDirect3DDevice8_SetTexture(dev, 0, NULL);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    IDirect3DDevice8_SetTextureStageState(dev, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    IDirect3DDevice8_SetTextureStageState(dev, 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, TRUE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_ALPHATESTENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_ZENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_FOGENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_SPECULARENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_STENCILENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_FILLMODE, D3DFILL_SOLID);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_COLORWRITEENABLE, 0xF);
    IDirect3DDevice8_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, (UINT)(n / 3), v, sizeof(SLVERT));
}

/* Scanlines on the game's own frame (no rotation): capture all state, draw, put every bit of it back. */
static void draw_scanlines(IDirect3DDevice8 *dev)
{
    static int said;
    IDirect3DSurface8 *rt = NULL;
    D3DSURFACE_DESC sd;
    D3DVIEWPORT8 oldvp, vp;
    DWORD block = 0;
    if (g_scan_str <= 0) return;
    if (FAILED(IDirect3DDevice8_GetRenderTarget(dev, &rt)) || !rt) return;
    const HRESULT got = IDirect3DSurface8_GetDesc(rt, &sd);
    IDirect3DSurface8_Release(rt);
    if (FAILED(got) || !sd.Width || !sd.Height) return;
    if (FAILED(IDirect3DDevice8_CreateStateBlock(dev, D3DSBT_ALL, &block))) {
        if (!said) { said = 1; logf_("scanlines: CreateStateBlock failed, overlay skipped\n"); }
        return;
    }
    const int haveVp = SUCCEEDED(IDirect3DDevice8_GetViewport(dev, &oldvp));
    vp.X = 0; vp.Y = 0; vp.Width = sd.Width; vp.Height = sd.Height; vp.MinZ = 0.0f; vp.MaxZ = 1.0f;
    IDirect3DDevice8_SetViewport(dev, &vp);
    if (SUCCEEDED(IDirect3DDevice8_BeginScene(dev))) {
        scan_draw(dev, sd.Width, sd.Height);
        IDirect3DDevice8_EndScene(dev);
    }
    IDirect3DDevice8_ApplyStateBlock(dev, block);
    IDirect3DDevice8_DeleteStateBlock(dev, block);
    if (haveVp) IDirect3DDevice8_SetViewport(dev, &oldvp);
}

/* ---- rotation --------------------------------------------------------------------------------------------------- */
/* The game draws into an off-screen render target (what it gets for "the back buffer"); at Present that picture is drawn,
   turned, onto the real back buffer, which is the size of the turned picture. One extra textured quad per frame on the GPU,
   so no extra frame of delay. One depth buffer, big enough for both passes, is shared by both. */
static IDirect3DTexture8 *g_offtex;
static IDirect3DSurface8 *g_offsurf, *g_realbb, *g_ds;
static UINT g_offw, g_offh, g_realw, g_realh;
static int g_rot_ok;

static void rot_release(void)
{
    if (g_offsurf) IDirect3DSurface8_Release(g_offsurf);
    if (g_offtex)  IDirect3DTexture8_Release(g_offtex);
    if (g_realbb)  IDirect3DSurface8_Release(g_realbb);
    if (g_ds)      IDirect3DSurface8_Release(g_ds);
    g_offsurf = NULL; g_offtex = NULL; g_realbb = NULL; g_ds = NULL;
    g_rot_ok = 0;
}

/* SyncFrames: a 1x1 copy out of the back buffer cannot finish until the GPU has finished every command queued before it,
   so the driver can never run frames ahead of the game. */
static IDirect3DSurface8 *g_syncdst;
static D3DFORMAT g_syncfmt;
static int g_sync_failed;
static void gpu_sync(IDirect3DDevice8 *dev)
{
    if (!g_sync || g_sync_failed) return;
    IDirect3DSurface8 *src = NULL;
    const int owned = !(g_rot_ok && g_realbb);
    if (owned) { if (FAILED(IDirect3DDevice8_GetBackBuffer(dev, 0, D3DBACKBUFFER_TYPE_MONO, &src)) || !src) { g_sync_failed = 1; return; } }
    else src = g_realbb;
    D3DSURFACE_DESC sd;
    if (SUCCEEDED(IDirect3DSurface8_GetDesc(src, &sd))) {
        if (g_syncdst && g_syncfmt != sd.Format) { IDirect3DSurface8_Release(g_syncdst); g_syncdst = NULL; }
        if (!g_syncdst) {
            if (FAILED(IDirect3DDevice8_CreateImageSurface(dev, 1, 1, sd.Format, &g_syncdst))) g_sync_failed = 1;
            else g_syncfmt = sd.Format;
        }
        const RECT r = { 0, 0, 1, 1 };
        if (g_syncdst && FAILED(IDirect3DDevice8_CopyRects(dev, src, &r, 1, g_syncdst, NULL))) g_sync_failed = 1;
    } else g_sync_failed = 1;
    if (owned) IDirect3DSurface8_Release(src);
    if (g_sync_failed) logf_("SyncFrames: the 1x1 copy failed, frame sync is off\n");
}

/* `game` holds the game's own parameters (its 640x480 size, depth format); `real` the parameters of the real device. */
static void rot_create(IDirect3DDevice8 *dev, const D3DPRESENT_PARAMETERS *game, const D3DPRESENT_PARAMETERS *real)
{
    g_offw = game->BackBufferWidth ? game->BackBufferWidth : 640;
    g_offh = game->BackBufferHeight ? game->BackBufferHeight : 480;
    g_realw = real->BackBufferWidth; g_realh = real->BackBufferHeight;
    HRESULT hr = IDirect3DDevice8_CreateTexture(dev, g_offw, g_offh, 1, D3DUSAGE_RENDERTARGET, real->BackBufferFormat, D3DPOOL_DEFAULT, &g_offtex);
    if (SUCCEEDED(hr)) hr = IDirect3DTexture8_GetSurfaceLevel(g_offtex, 0, &g_offsurf);
    if (SUCCEEDED(hr)) hr = oGetBackBuffer(dev, 0, D3DBACKBUFFER_TYPE_MONO, &g_realbb);
    if (SUCCEEDED(hr) && game->EnableAutoDepthStencil) {
        const UINT dw = g_offw > g_realw ? g_offw : g_realw, dh = g_offh > g_realh ? g_offh : g_realh;
        hr = IDirect3DDevice8_CreateDepthStencilSurface(dev, dw, dh, game->AutoDepthStencilFormat, D3DMULTISAMPLE_NONE, &g_ds);
    }
    if (SUCCEEDED(hr)) hr = IDirect3DDevice8_SetRenderTarget(dev, g_offsurf, g_ds);
    if (FAILED(hr)) { logf_("rotation: could not set up the off-screen target (%08lX), rotation is off\n", (unsigned long)hr); rot_release(); return; }
    g_rot_ok = 1;
    logf_("rotation: %d, game %ux%u drawn off-screen, real back buffer %ux%u\n", g_rot, g_offw, g_offh, g_realw, g_realh);
}

static HRESULT rot_present(IDirect3DDevice8 *dev, const RECT *src, const RECT *dst, HWND wnd, const RGNDATA *rgn)
{
    DWORD block = 0;
    D3DVIEWPORT8 oldvp, vp;
    const int haveVp = SUCCEEDED(IDirect3DDevice8_GetViewport(dev, &oldvp));
    const int haveBlock = SUCCEEDED(IDirect3DDevice8_CreateStateBlock(dev, D3DSBT_ALL, &block));
    if (SUCCEEDED(IDirect3DDevice8_SetRenderTarget(dev, g_realbb, g_ds))) {
        vp.X = 0; vp.Y = 0; vp.Width = g_realw; vp.Height = g_realh; vp.MinZ = 0.0f; vp.MaxZ = 1.0f;
        IDirect3DDevice8_SetViewport(dev, &vp);
        IDirect3DDevice8_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xFF000000, 1.0f, 0);      // the bars beside the turned picture
        if (SUCCEEDED(IDirect3DDevice8_BeginScene(dev))) {
            // the picture's size once turned, fitted into the back buffer and centred
            const int flat = (g_rot == 0 || g_rot == 180);               // not turned a quarter: width stays width
            const float pw = (float)(flat ? g_offw : g_offh), ph = (float)(flat ? g_offh : g_offw);
            float sc = (float)g_realw / pw; if ((float)g_realh / ph < sc) sc = (float)g_realh / ph;
            const float dw = pw * sc, dh = ph * sc;
            const float x0 = floorf(((float)g_realw - dw) * 0.5f) - 0.5f, y0 = floorf(((float)g_realh - dh) * 0.5f) - 0.5f;
            const float x1 = x0 + dw, y1 = y0 + dh;
            // texture coordinates of the destination's top-left, top-right, bottom-left, bottom-right corners
            static const float uv[4][8] = {
                { 1, 0,  1, 1,  0, 0,  0, 1 },      // 90: the picture turned a quarter turn counter-clockwise
                { 1, 1,  0, 1,  1, 0,  0, 0 },      // 180
                { 0, 1,  0, 0,  1, 1,  1, 0 },      // 270: a quarter turn clockwise
                { 0, 0,  1, 0,  0, 1,  1, 1 } };    // 0: not turned (fullscreen with KeepAspect)
            const float *t = uv[g_rot == 90 ? 0 : g_rot == 180 ? 1 : g_rot == 270 ? 2 : 3];
            const RTVERT q[4] = { { x0, y0, 0, 1, t[0], t[1] }, { x1, y0, 0, 1, t[2], t[3] },
                                  { x0, y1, 0, 1, t[4], t[5] }, { x1, y1, 0, 1, t[6], t[7] } };
            IDirect3DDevice8_SetVertexShader(dev, RT_FVF);
            IDirect3DDevice8_SetPixelShader(dev, 0);
            IDirect3DDevice8_SetTexture(dev, 0, (IDirect3DBaseTexture8 *)g_offtex);
            IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
            IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
            IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
            IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_MINFILTER, g_smooth ? D3DTEXF_LINEAR : D3DTEXF_POINT);
            IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_MAGFILTER, g_smooth ? D3DTEXF_LINEAR : D3DTEXF_POINT);
            IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP);
            IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP);
            IDirect3DDevice8_SetTextureStageState(dev, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
            IDirect3DDevice8_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, FALSE);
            IDirect3DDevice8_SetRenderState(dev, D3DRS_ALPHATESTENABLE, FALSE);
            IDirect3DDevice8_SetRenderState(dev, D3DRS_ZENABLE, FALSE);
            IDirect3DDevice8_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
            IDirect3DDevice8_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
            IDirect3DDevice8_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
            IDirect3DDevice8_SetRenderState(dev, D3DRS_FOGENABLE, FALSE);
            IDirect3DDevice8_SetRenderState(dev, D3DRS_SPECULARENABLE, FALSE);
            IDirect3DDevice8_SetRenderState(dev, D3DRS_STENCILENABLE, FALSE);
            IDirect3DDevice8_SetRenderState(dev, D3DRS_FILLMODE, D3DFILL_SOLID);
            IDirect3DDevice8_SetRenderState(dev, D3DRS_COLORWRITEENABLE, 0xF);
            IDirect3DDevice8_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, q, sizeof(RTVERT));
            if (g_scan && g_scan_str > 0) scan_draw(dev, g_realw, g_realh);          // crisp, at the output's own resolution
            IDirect3DDevice8_EndScene(dev);
        }
    }
    const HRESULT hr = oPresent(dev, src, dst, wnd, rgn);
    gpu_sync(dev);
    IDirect3DDevice8_SetTexture(dev, 0, NULL);
    IDirect3DDevice8_SetRenderTarget(dev, g_offsurf, g_ds);                    // back to the game's picture; this resets the viewport
    if (haveBlock) { IDirect3DDevice8_ApplyStateBlock(dev, block); IDirect3DDevice8_DeleteStateBlock(dev, block); }
    if (haveVp) IDirect3DDevice8_SetViewport(dev, &oldvp);
    return hr;
}

/* The patched game.exe (see patcher/) has a .gwg section whose byte at 0x5C8000 the game sets while the title   */
/* would show "PRESS START BUTTON TO START". Read and clear it once per frame.                                   */
static int g_has_patch = -1;
static int menu_frame(void)
{
    if (g_has_patch < 0) {
        MEMORY_BASIC_INFORMATION mbi;
        g_has_patch = VirtualQuery((void *)0x5C8000, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
              *(const volatile DWORD *)0x5C8040 == 0x800005C6u;
        logf_("mode select: patched game.exe %s\n", g_has_patch ? "found" : "not found");
    }
    if (!g_has_patch) return 0;
    const int vis = *(volatile BYTE *)0x5C8000 != 0;
    *(volatile BYTE *)0x5C8000 = 0;
    return vis;
}


/* ---- mode select overlay --------------------------------------------------------------------------------------- */
/* While the title would show "PRESS START BUTTON TO START" the patched game.exe skips that text and raises a flag    */
/* (it blinks, so the overlay is held for a moment after each flag). The two lines are drawn in the game's own frame, */
/* before rotation and scanlines, so they turn with the picture. Up/Down choose; the choice is kept in the byte at     */
/* 0x5C8010 (0 = ORIGINAL ARCADE, 1 = ARRANGE MODE) for the game code that starts the chosen mode.                      */
enum { MS_TW = 512, MS_TH = 128 };
static IDirect3DTexture8 *g_mstex;
static int g_mssel, g_msdrawn = -1, g_msfail;

static void ms_fill(DWORD *px, int sel)
{
    static const char *const text[2] = { "ORIGINAL ARCADE", "ARRANGE MODE" };
    static BYTE fillm[MS_TW * MS_TH], outl[MS_TW * MS_TH];
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = MS_TW; bi.bmiHeader.biHeight = -MS_TH;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL;
    HDC dc = CreateCompatibleDC(NULL);
    HBITMAP bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    memset(px, 0, MS_TW * MS_TH * 4);
    if (!bm || !bits) { if (bm) DeleteObject(bm); DeleteDC(dc); return; }
    HGDIOBJ oldb = SelectObject(dc, bm);
    HFONT font = CreateFontA(-38, 0, 0, 0, FW_BOLD, 0, 0, 0, ANSI_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, "Arial");
    HGDIOBJ oldf = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255, 255, 255)); SetTextAlign(dc, TA_CENTER | TA_TOP);
    for (int pass = 0; pass < 2; pass++) {
        memset(bits, 0, MS_TW * MS_TH * 4);
        for (int i = 0; i < 2; i++) {
            char line[40];
            snprintf(line, sizeof line, i == sel ? "> %s <" : "%s", text[i]);
            const int y = 10 + i * 64, n = (int)strlen(line);
            if (pass == 0) { for (int dy = -3; dy <= 3; dy++) for (int dx = -3; dx <= 3; dx++) if (dx * dx + dy * dy <= 10) TextOutA(dc, MS_TW / 2 + dx, y + dy, line, n); }
            else TextOutA(dc, MS_TW / 2, y, line, n);
        }
        GdiFlush();
        BYTE *dst = pass == 0 ? outl : fillm;
        for (int i = 0; i < MS_TW * MS_TH; i++) dst[i] = ((const BYTE *)bits)[i * 4];
    }
    for (int y = 0; y < MS_TH; y++) for (int x = 0; x < MS_TW; x++) {
        const int i = y * MS_TW + x, ln = y >= 64, f = fillm[i], o = outl[i];
        int a = f > o ? f : o;
        if (!a) continue;
        const int on = ln == sel;
        const int cr = on ? 255 : 190, cg = on ? 214 : 190, cb = on ? 64 : 190;
        a = a * (on ? 256 : 150) / 256;
        px[i] = ((DWORD)a << 24) | ((DWORD)(cr * f / 255) << 16) | ((DWORD)(cg * f / 255) << 8) | (DWORD)(cb * f / 255);
    }
    SelectObject(dc, oldf); DeleteObject(font);
    SelectObject(dc, oldb); DeleteObject(bm); DeleteDC(dc);
}

static void ms_draw(IDirect3DDevice8 *dev)
{
    if (g_msfail) return;
    IDirect3DSurface8 *rt = NULL;
    D3DSURFACE_DESC sd;
    if (FAILED(IDirect3DDevice8_GetRenderTarget(dev, &rt)) || !rt) return;
    const HRESULT got = IDirect3DSurface8_GetDesc(rt, &sd);
    IDirect3DSurface8_Release(rt);
    if (FAILED(got) || !sd.Width || !sd.Height) return;
    if (!g_mstex) {
        if (FAILED(IDirect3DDevice8_CreateTexture(dev, MS_TW, MS_TH, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_mstex))) {
            g_msfail = 1; logf_("mode select: CreateTexture failed, overlay off\n"); return;
        }
        g_msdrawn = -1;
    }
    if (g_msdrawn != g_mssel) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(IDirect3DTexture8_LockRect(g_mstex, 0, &lr, NULL, 0))) {
            static DWORD px[MS_TW * MS_TH];
            ms_fill(px, g_mssel);
            for (int y = 0; y < MS_TH; y++) memcpy((BYTE *)lr.pBits + (size_t)y * lr.Pitch, px + y * MS_TW, MS_TW * 4);
            IDirect3DTexture8_UnlockRect(g_mstex, 0);
            g_msdrawn = g_mssel;
        }
    }
    DWORD block = 0;
    if (FAILED(IDirect3DDevice8_CreateStateBlock(dev, D3DSBT_ALL, &block))) return;
    D3DVIEWPORT8 oldvp, vp;
    const int haveVp = SUCCEEDED(IDirect3DDevice8_GetViewport(dev, &oldvp));
    vp.X = 0; vp.Y = 0; vp.Width = sd.Width; vp.Height = sd.Height; vp.MinZ = 0.0f; vp.MaxZ = 1.0f;
    IDirect3DDevice8_SetViewport(dev, &vp);
    if (SUCCEEDED(IDirect3DDevice8_BeginScene(dev))) {
        /* the upright (portrait) picture is the game's frame turned a quarter turn: portrait (px,py) is the frame's
           x = (1-py)*W, y = px*H. The block is 0.8 of the portrait width, 0.15 of its height, centred at (0.5, 0.825). */
        const float W = (float)sd.Width, H = (float)sd.Height;
        const float pxs[4] = { 0.1f, 0.9f, 0.1f, 0.9f }, pys[4] = { 0.75f, 0.75f, 0.90f, 0.90f };
        const float us[4] = { 0, 1, 0, 1 }, vs[4] = { 0, 0, 1, 1 };
        RTVERT q[4];
        for (int k = 0; k < 4; k++) { q[k].x = (1.0f - pys[k]) * W - 0.5f; q[k].y = pxs[k] * H - 0.5f; q[k].z = 0; q[k].rhw = 1; q[k].u = us[k]; q[k].v = vs[k]; }
        IDirect3DDevice8_SetVertexShader(dev, RT_FVF);
        IDirect3DDevice8_SetPixelShader(dev, 0);
        IDirect3DDevice8_SetTexture(dev, 0, (IDirect3DBaseTexture8 *)g_mstex);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_MINFILTER, D3DTEXF_LINEAR);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_MAGFILTER, D3DTEXF_LINEAR);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP);
        IDirect3DDevice8_SetTextureStageState(dev, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        IDirect3DDevice8_SetTextureStageState(dev, 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, TRUE);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_ALPHATESTENABLE, FALSE);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_ZENABLE, FALSE);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_FOGENABLE, FALSE);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_SPECULARENABLE, FALSE);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_STENCILENABLE, FALSE);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_FILLMODE, D3DFILL_SOLID);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_COLORWRITEENABLE, 0xF);
        IDirect3DDevice8_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, q, sizeof(RTVERT));
        IDirect3DDevice8_EndScene(dev);
    }
    IDirect3DDevice8_ApplyStateBlock(dev, block);
    IDirect3DDevice8_DeleteStateBlock(dev, block);
    if (haveVp) IDirect3DDevice8_SetViewport(dev, &oldvp);
}

static void menu_overlay(IDirect3DDevice8 *dev)
{
    static unsigned prev;
    static int was;
    static DWORD last, since;
    if (menu_frame()) last = GetTickCount();
    if (!g_has_patch) return;
    const DWORD now = GetTickCount();
    const int active = last && now - last < 700;
    const unsigned in = g_menu_in, edge = in & ~prev;
    prev = in;
    if (active && !was) { g_mssel = 0; since = now; logf_("mode select: shown\n"); }
    if (!active && was) logf_("mode select: gone, choice %d\n", g_mssel);
    was = active;
    if (active) {
        if (edge & (1u << IN_UP))   g_mssel = 0;
        if (edge & (1u << IN_DOWN)) g_mssel = 1;
    }
    *(volatile DWORD *)0x5C8010 = (DWORD)g_mssel;
    if (active) ms_draw(dev);
    (void)since;
}

static HRESULT STDMETHODCALLTYPE hPresent(IDirect3DDevice8 *dev, const RECT *src, const RECT *dst, HWND wnd, const RGNDATA *rgn)
{
    menu_overlay(dev);
    if (g_rot_ok) return rot_present(dev, src, dst, wnd, rgn);
    draw_scanlines(dev);
    const HRESULT hr = oPresent(dev, src, dst, wnd, rgn);
    gpu_sync(dev);
    return hr;
}

/* The game asks for "the back buffer" to draw into: hand it the off-screen target. */
static HRESULT STDMETHODCALLTYPE hGetBackBuffer(IDirect3DDevice8 *dev, UINT idx, D3DBACKBUFFER_TYPE type, IDirect3DSurface8 **out)
{
    if (g_rot_ok && idx == 0 && out) { *out = g_offsurf; IDirect3DSurface8_AddRef(g_offsurf); return S_OK; }
    return oGetBackBuffer(dev, idx, type, out);
}

static HRESULT STDMETHODCALLTYPE hReset(IDirect3DDevice8 *dev, D3DPRESENT_PARAMETERS *pp)
{
    const D3DPRESENT_PARAMETERS game = *pp;
    if (g_pipe) rot_release();                                  // default-pool surfaces must be gone before a Reset
    make_windowed(pp, pp->hDeviceWindow);
    const D3DPRESENT_PARAMETERS real = *pp;
    const HRESULT hr = oReset(dev, pp);
    if (g_pipe) {
        pp->BackBufferWidth = game.BackBufferWidth; pp->BackBufferHeight = game.BackBufferHeight;      // the game keeps its own view
        pp->EnableAutoDepthStencil = game.EnableAutoDepthStencil; pp->MultiSampleType = game.MultiSampleType;
        if (SUCCEEDED(hr)) rot_create(dev, &game, &real);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hCreateDevice(IDirect3D8 *d3d, UINT ad, D3DDEVTYPE type, HWND focus,
                                               DWORD flags, D3DPRESENT_PARAMETERS *pp, IDirect3DDevice8 **out)
{
    logf_("d3d: CreateDevice %ux%u fmt %d windowed %d, %u back buffer(s), swap %d, flags %08lX, interval %u\n",
          pp->BackBufferWidth, pp->BackBufferHeight, pp->BackBufferFormat, pp->Windowed, pp->BackBufferCount,
          (int)pp->SwapEffect, (unsigned long)pp->Flags, pp->FullScreen_PresentationInterval);
    timeBeginPeriod(1);                                            // 1 ms timer and Sleep resolution for the whole run
    const D3DPRESENT_PARAMETERS game = *pp;
    make_windowed(pp, pp->hDeviceWindow ? pp->hDeviceWindow : focus);
    const D3DPRESENT_PARAMETERS real = *pp;
    HRESULT hr = oCreateDevice(d3d, AD(ad), type, focus, flags, pp, out);
    logf_("d3d: CreateDevice -> %08lX\n", (unsigned long)hr);
    if (g_pipe) {                                               // the game keeps its own view of its back buffer
        pp->BackBufferWidth = game.BackBufferWidth; pp->BackBufferHeight = game.BackBufferHeight;
        pp->EnableAutoDepthStencil = game.EnableAutoDepthStencil; pp->MultiSampleType = game.MultiSampleType;
    }
    if (SUCCEEDED(hr) && *out && !oReset) {
        oReset = (Reset_t)(*out)->lpVtbl->Reset;
        patch_ptr((void **)&(*out)->lpVtbl->Reset, (void *)hReset);
    }
    if (SUCCEEDED(hr) && *out && (g_scan || g_pipe || g_sync) && !oPresent) {
        oPresent = (Present_t)(*out)->lpVtbl->Present;
        patch_ptr((void **)&(*out)->lpVtbl->Present, (void *)hPresent);
        if (g_scan) logf_("scanlines: on, strength %d, every %d px, %s\n", g_scan_str, g_scan_gap, g_scan_vert ? "vertical" : "horizontal");
    }
    if (SUCCEEDED(hr) && *out && g_pipe && !oGetBackBuffer) {
        oGetBackBuffer = (GetBackBuffer_t)(*out)->lpVtbl->GetBackBuffer;
        patch_ptr((void **)&(*out)->lpVtbl->GetBackBuffer, (void *)hGetBackBuffer);
    }
    if (SUCCEEDED(hr) && *out && g_pipe) rot_create(*out, &game, &real);
    return hr;
}

static IDirect3D8 *WINAPI hDirect3DCreate8(UINT sdk)
{
    IDirect3D8 *d = oDirect3DCreate8(sdk);
    if (d && !oCreateDevice) {
        g_d3d = d;
        oCreateDevice = (CreateDevice_t)d->lpVtbl->CreateDevice;
        oGetAdapterModeCount = (GetAdapterModeCount_t)d->lpVtbl->GetAdapterModeCount;
        oEnumAdapterModes = (EnumAdapterModes_t)d->lpVtbl->EnumAdapterModes;
        choose_monitor(d);
        oGetAdapterIdentifier = (GetAdapterIdentifier_t)d->lpVtbl->GetAdapterIdentifier;
        oGetAdapterDisplayMode = (GetAdapterDisplayMode_t)d->lpVtbl->GetAdapterDisplayMode;
        oCheckDeviceType = (CheckDeviceType_t)d->lpVtbl->CheckDeviceType;
        oCheckDeviceFormat = (CheckDeviceFormat_t)d->lpVtbl->CheckDeviceFormat;
        oCheckDeviceMultiSampleType = (CheckDeviceMultiSampleType_t)d->lpVtbl->CheckDeviceMultiSampleType;
        oCheckDepthStencilMatch = (CheckDepthStencilMatch_t)d->lpVtbl->CheckDepthStencilMatch;
        oGetDeviceCaps = (GetDeviceCaps_t)d->lpVtbl->GetDeviceCaps;
        patch_ptr((void **)&d->lpVtbl->GetAdapterIdentifier, (void *)hGetAdapterIdentifier);
        patch_ptr((void **)&d->lpVtbl->GetAdapterDisplayMode, (void *)hGetAdapterDisplayMode);
        patch_ptr((void **)&d->lpVtbl->CheckDeviceType, (void *)hCheckDeviceType);
        patch_ptr((void **)&d->lpVtbl->CheckDeviceFormat, (void *)hCheckDeviceFormat);
        patch_ptr((void **)&d->lpVtbl->CheckDeviceMultiSampleType, (void *)hCheckDeviceMultiSampleType);
        patch_ptr((void **)&d->lpVtbl->CheckDepthStencilMatch, (void *)hCheckDepthStencilMatch);
        patch_ptr((void **)&d->lpVtbl->GetDeviceCaps, (void *)hGetDeviceCaps);
        patch_ptr((void **)&d->lpVtbl->CreateDevice, (void *)hCreateDevice);
        patch_ptr((void **)&d->lpVtbl->GetAdapterModeCount, (void *)hGetAdapterModeCount);
        patch_ptr((void **)&d->lpVtbl->EnumAdapterModes, (void *)hEnumAdapterModes);
    }
    return d;
}

/* ================================================================== */
/* English test menu                                                   */
/* ================================================================== */
/* Every test-menu string is stored as a {Japanese, English} pair, picked by a language byte at
   [test object + 0x14C]. The game only ever writes 0 there, at 0x51C698 (mov [esi+14Ch], bl).
   Replace that 6-byte instruction with a call to a stub that writes 1 instead. */

/* Every Japanese test-menu string game.exe pushes, with its English text: the game's own English
   twin where there is one, otherwise a translation. Each "push imm32" of a Japanese string is
   re-pointed at the English one. (The language byte alone only covers some screens: many dialogs
   push the Japanese half of a pair directly.) Generated from game.exe's .rdata. */
static const struct { DWORD va; const char *en; } MENU_EN[] = {
    { 0x5993F8, "RETURN : Press TEST or SERVICE BUTTON" },       /* テスト又はサービススイッチで戻る */
    { 0x599448, " D" },                                          /* 下 */
    { 0x599454, " L+R " },                                       /* 左＋右 */
    { 0x599460, " U" },                                          /* 上 */
    { 0x599470, "JOYSTICK" },                                    /* ジョイスティック */
    { 0x599484, "BUTTON" },                                      /* ボタン */
    { 0x599494, "START" },                                       /* スタート : */
    { 0x5994A8, "PLAYER" },                                      /* プレイヤー */
    { 0x5994BC, "COIN" },                                        /* コイン */
    { 0x5994DC, "<<INPUT DEVICE TEST>>" },                       /* <<入力テスト>> */
    { 0x599508, "ACTION    : Press BUTTON" },                    /* 決定　　：ボタン */
    { 0x599540, "SELECTION : JOYSTICK Right or Left" },          /* 項目移動：ジョイスティックの左右 */
    { 0x599580, "Keep setting and return." },                    /* 設定を初期化せずに戻る */
    { 0x5995B8, "Load setup default and return." },              /* 設定を初期化して戻る */
    { 0x5995D8, "[NO]" },                                        /* [いいえ] */
    { 0x5995E8, "NO" },                                          /* いいえ */
    { 0x5995F4, "YES" },                                         /* はい */
    { 0x599604, "[YES]" },                                       /* [はい] */
    { 0x599620, "Load setup default?" },                         /* 設定を全て初期値に戻しますか？ */
    { 0x599654, "<<FACTORY SETTING>>" },                         /* <<初期設定値に戻す>> */
    { 0x599690, "Keep high-score data and return." },            /* データを消去せずに戻る */
    { 0x5996CC, "Clear high-score data and return." },           /* データを消去して戻る */
    { 0x5996FC, "Clear high-score data?" },                      /* ハイスコアを消去しますか？ */
    { 0x599734, "<<RESETTING HIGH-SCORE>>" },                    /* <<ハイスコア消去>> */
    { 0x599788, "YOKUSIN GIGAWING GENERATIONS Ver.2.02J" },      /* 翼神 GIGAWING GENERATIONS Ver.2.02J */
    { 0x5997EC, "SELECTION : JOYSTICK Up or Down" },             /* 項目移動：ジョイスティックの上下 */
    { 0x599824, "End of TESTMODE." },                            /* ゲームに戻る */
    { 0x59984C, "Clear high-score data." },                      /* ハイスコアの消去 */
    { 0x599894, "Load default values to the system configuration." }, /* 全ての設定を初期値に戻す */
    { 0x5998C8, "Set difficulty level." },                       /* 難易度などの設定 */
    { 0x5998FC, "Setup coin register setting." },                /* コイン、コンティニューなどの設定 */
    { 0x599944, "Tune the volume and sound balance." },          /* 音の試聴、音量/バランスの設定 */
    { 0x599980, "BUTTON and JOYSTICK test." },                   /* ジョイスティック、ボタンの動作確認 */
    { 0x5999D0, "Adjust the ratio and color of the screen." },   /* 画面の縦横比, 色の確認 */
    { 0x599A00, "RESETTING HIGH-SCORE" },                        /* ハイスコア消去 */
    { 0x599A20, "FACTORY SETTING" },                             /* 初期設定値に戻す */
    { 0x599A48, "GAME CONFIGURATION" },                          /* ゲーム設定 */
    { 0x599A60, "SYSTEM TEST" },                                 /* システム設定 */
    { 0x599A7C, "SOUND TEST" },                                  /* サウンド設定 */
    { 0x599AA0, "INPUT DEVICE TEST" },                           /* 入力テスト */
    { 0x599AC0, "SCREEN ADJUSTMENT" },                           /* 画面テスト */
    { 0x599AD8, "EXIT(RESET)" },                                 /* 終了(リセット) */
    { 0x599AF8, "<<TEST MODE>>" },                               /* <<テストモード>> */
    { 0x599B0C, "RETURN" },                                      /* 戻る */
    { 0x599B14, "BOMB STOCK" },                                  /* ボムストック */
    { 0x599B24, "SHIP STOCK" },                                  /* 自機ストック */
    { 0x599B34, "LEVEL" },                                       /* 難易度 */
    { 0x599BEC, "SAVE ALL MODIFICATIONS?" },                     /* 全ての変更点をセーブしますか？ */
    { 0x599C0C, "ACTION : Press BUTTON" },                       /* 決定：ボタン */
    { 0x599C44, "CHANGE VALUE : JOYSTICK Right or Left" },       /* 値の変更：ジョイスティックの左右 */
    { 0x599C98, "Return to game without saving modifications." }, /* 設定を保存しないで戻る */
    { 0x599CDC, "Save all modifications and return to game." },  /* 設定を保存して戻る */
    { 0x599D08, "GameConfiguration End." },                      /* ゲーム設定の終了 */
    { 0x599D28, "Bomb stock." },                                 /* ボムストック数の設定 */
    { 0x599D4C, "Ship stock." },                                 /* 自機ストック数の設定 */
    { 0x599D78, "Game difficulty." },                            /* ゲーム難易度の設定 */
    { 0x599D8C, "HARD" },                                        /* 難しい */
    { 0x599D94, "EASY" },                                        /* 易しい */
    { 0x599D9C, "<<GAME CONFIGURATION>>" },                      /* <<ゲーム設定>> */
    { 0x599DFC, "DEMO'S SOUND" },                                /* デモ時効果音 */
    { 0x599E18, "CONTINUE" },                                    /* コンティニュー */
    { 0x599E38, "CONTINUE COIN" },                               /* コンティニュー料金 */
    { 0x599E54, "CREDIT" },                                      /* クレジット */
    { 0x599E74, "OPERATING SET UP" },                            /* オペレート設定 */
    { 0x599F0C, "ON" },                                          /* あり */
    { 0x599F14, "OFF" },                                         /* なし */
    { 0x599F28, "SAME PLAY" },                                   /* プレイ料金と同じ */
    { 0x599F48, "FREE PLAY" },                                   /* フリープレイ */
    { 0x599F64, "NORMAL PLAY" },                                 /* 通常プレイ */
    { 0x599F70, "End of SYSTEM TEST." },                         /* システム設定の終了 */
    { 0x599F84, "Sound effects during demo." },                  /* デモ時の効果音の有無 */
    { 0x599F9C, "Allow continue." },                             /* コンティニューの有無 */
    { 0x599FB4, "Coins needed to continue." },                   /* 継続プレイに必要なコイン数の設定 */
    { 0x599FD8, "Credits given per coin set." },                 /* 有効コイン数当たりのクレジット数の設定 */
    { 0x59A000, "Coins needed for credits." },                   /* クレジットが有効になるコイン数の設定 */
    { 0x59A028, "Normal play / free play." },                    /* 通常プレイ/フリープレイの設定 */
    { 0x59A058, "<<SET SYSTEM>>" },                              /* <<システム設定>> */
    { 0x59A100, "R" },                                           /* 右 */
    { 0x59A104, "L" },                                           /* 左 */
    { 0x59A108, "HIGH" },                                        /* 大 */
    { 0x59A10C, "LOW" },                                         /* 小 */
    { 0x59A124, "End of SOUND TEST" },                           /* サウンド設定の終了 */
    { 0x59A14C, "Set panning balance" },                         /* 左右バランスの設定 */
    { 0x59A170, "Set BGM volume" },                              /* ＢＧＭの音量を設定 */
    { 0x59A194, "Set SE volume" },                               /* ＳＥの音量を設定 */
    { 0x59A1A8, "Press BUTTON to play BGM." },                   /* ボタンを押すとＢＧＭが鳴る */
    { 0x59A1C4, "Press BUTTON to play SE." },                    /* ボタンを押すとＳＥが鳴る */
    { 0x59A1E0, "CHANGE : JOYSTICK Right or Left" },             /* 変更：ジョイスティック左右 */
    { 0x59A1FC, "SELECT : JOYSTICK Up or Down" },                /* 選択：ジョイスティック上下 */
    { 0x59A224, "Listen BGM." },                                 /* ＢＧＭ再生中 */
    { 0x59A240, "Listen SE." },                                  /* ＳＥ再生中 */
    { 0x59A254, "BALANCE" },                                     /* バランス */
    { 0x59A26C, "BGM VOLUME" },                                  /* ＢＧＭ音量 */
    { 0x59A284, "SE VOLUME" },                                   /* ＳＥ音量  */
    { 0x59A294, "BGM" },                                         /* ＢＧＭ */
    { 0x59A2A0, "SE" },                                          /* ＳＥ */
    { 0x59A2B8, "<<SOUND TEST>>" },                              /* <<サウンド設定>> */
};

static void patch_menu_strings(void)
{
    BYTE *lo = (BYTE *)0x401000, *hi = (BYTE *)0x56D000;   /* .text */
    DWORD old;
    int n = 0;
    VirtualProtect(lo, hi - lo, PAGE_EXECUTE_READWRITE, &old);
    for (BYTE *p = lo; p + 5 <= hi; p++) {
        if (*p != 0x68) continue;                           /* push imm32 */
        DWORD v = *(DWORD *)(p + 1);
        for (unsigned i = 0; i < sizeof MENU_EN / sizeof MENU_EN[0]; i++)
            if (v == MENU_EN[i].va) {
                *(DWORD *)(p + 1) = (DWORD)MENU_EN[i].en; n++;
                /* {JP, EN} pairs are built as push/mov ecx/call x2 (15 bytes each). Some have an
                   empty English half (0x5A4C88 = ""), which the English menu would show as blank. */
                BYTE *q = p + 15;
                if (q + 5 <= hi && q[0] == 0x68 && *(DWORD *)(q + 1) == 0x5A4C88)
                    *(DWORD *)(q + 1) = (DWORD)MENU_EN[i].en;
                break;
            }
    }
    VirtualProtect(lo, hi - lo, old, &old);
    FlushInstructionCache(GetCurrentProcess(), lo, hi - lo);
    logf_("lang: %d Japanese-only menu strings re-pointed to English\n", n);
}

static void patch_language(int english)
{
    BYTE *at = (BYTE *)0x51C698;
    static const BYTE orig[6] = { 0x88, 0x9E, 0x4C, 0x01, 0x00, 0x00 };
    if (!english) return;
    if (memcmp(at, orig, sizeof orig)) { logf_("lang: unexpected code at %p, not patched\n", (void *)at); return; }
    BYTE *stub = VirtualAlloc(NULL, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!stub) return;
    static const BYTE body[8] = { 0xC6, 0x86, 0x4C, 0x01, 0x00, 0x00, 0x01,   /* mov byte [esi+14Ch], 1 */
                                  0xC3 };                                     /* ret */
    memcpy(stub, body, sizeof body);
    DWORD old;
    VirtualProtect(at, 6, PAGE_EXECUTE_READWRITE, &old);
    at[0] = 0xE8;                                                  /* call stub */
    *(DWORD *)(at + 1) = (DWORD)(stub - (at + 5));
    at[5] = 0x90;                                                  /* nop */
    VirtualProtect(at, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 6);
    /* the English "ACTION : Press BUTTON" line (0x5997AC) is padded with full-width spaces (81 40),
       which draw as junk outside a Japanese locale: turn them into two ASCII spaces */
    BYTE *str = (BYTE *)0x5997AC;
    if (!memcmp(str, "ACTION", 6)) {
        VirtualProtect(str, 32, PAGE_READWRITE, &old);
        for (int i = 0; i + 1 < 32 && str[i]; i++)
            if (str[i] == 0x81 && str[i + 1] == 0x40) { str[i] = str[i + 1] = ' '; i++; }
        VirtualProtect(str, 32, old, &old);
    }
    patch_menu_strings();
    logf_("lang: test menu set to English\n");
}

/* The test menu's EXIT(RESET) ends the game: the "testmode" state (0x449D49) builds the menu with the next  */
/* state "quit" (push 0x56EED0 at 0x449DDA), which closes the window. On a cabinet that is a reset, on a PC   */
/* it just quits. Point it at the "boot" state (0x56EDF8, the state the game starts in), which runs through to the title.
   ("title" itself froze: it cannot be entered straight from the test menu.) */
/*         */
static void patch_testmode_exit(void)
{
    BYTE *at = (BYTE *)0x449DDA;
    static const BYTE orig[5] = { 0x68, 0xD0, 0xEE, 0x56, 0x00 };   /* push offset "quit"  */
    if (memcmp(at, orig, sizeof orig)) { logf_("testmode: unexpected code at %p, not patched\n", (void *)at); return; }
    DWORD old;
    VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &old);
    at[1] = 0xF8; at[2] = 0xED;                                      /* push offset "boot" (0x56EDF8) */
    VirtualProtect(at, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 5);
    logf_("testmode: EXIT(RESET) reboots to the title\n");
}

/* ================================================================== */
/* IAT patching                                                        */
/* ================================================================== */
static int hook_iat(HMODULE mod, const char *dll, const char *fn, void *hook, void **orig)
{
    BYTE *base = (BYTE *)mod;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return 0;
    for (IMAGE_IMPORT_DESCRIPTOR *imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); imp->Name; imp++) {
        if (lstrcmpiA((char *)(base + imp->Name), dll)) continue;
        IMAGE_THUNK_DATA *names = (IMAGE_THUNK_DATA *)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        IMAGE_THUNK_DATA *addrs = (IMAGE_THUNK_DATA *)(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; names++, addrs++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME *ibn = (IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData);
            if (strcmp((char *)ibn->Name, fn)) continue;
            if (orig) *orig = (void *)addrs->u1.Function;
            patch_ptr((void **)&addrs->u1.Function, hook);
            return 1;
        }
    }
    return 0;
}

#define HOOK(dll, name) do { \
        if (!hook_iat(exe, dll, #name, (void *)h##name, (void **)&o##name)) logf_("hook %s!%s: not found\n", dll, #name); \
    } while (0)
#define HOOKN(dll, name) do { \
        if (!hook_iat(exe, dll, #name, (void *)h##name, NULL)) logf_("hook %s!%s: not found\n", dll, #name); \
    } while (0)

static void install(void)
{
    HMODULE exe = GetModuleHandleA(NULL);
    char *slash;

    GetModuleFileNameA(exe, g_dir, sizeof g_dir);
    if ((slash = strrchr(g_dir, '\\'))) slash[1] = 0;
    snprintf(g_ini, sizeof g_ini, "%sgwg_shim.ini", g_dir);
    snprintf(g_savedir, sizeof g_savedir, "%ssave\\", g_dir);
    CreateDirectoryA(g_savedir, NULL);

    snprintf(g_logpath, sizeof g_logpath, "%sgwg_shim.log", g_dir);

    if (GetFileAttributesA(g_ini) == INVALID_FILE_ATTRIBUTES) {
        FILE *f = fopen(g_ini, "wb");
        if (f) { fwrite(DEFAULT_INI, 1, sizeof DEFAULT_INI - 1, f); fclose(f); }
    }
    if (ini_int("Debug", "Log", 0)) g_log = fopen(g_logpath, "w");
    g_windowed = ini_int("Video", "Windowed", 1);
    g_winscale = ini_int("Video", "WindowScale", 1);
    g_rot      = ini_int("Video", "Rotation", 0);
    g_sync     = ini_int("Video", "SyncFrames", 1);
    g_bufs     = ini_int("Video", "BackBuffers", 1);
    if (g_bufs < 0) g_bufs = 0;
    if (g_rot != 90 && g_rot != 180 && g_rot != 270) g_rot = 0;
    g_keep     = ini_int("Video", "KeepAspect", 1) != 0;
    g_smooth   = ini_int("Video", "Smoothing", 0) != 0;
    /* an enlarged window is normally stretched (filtered) by the driver at Present: for sharp pixels scale it here */
    g_pipe     = g_rot || (!g_windowed && g_keep) || (!g_smooth && g_windowed && g_winscale > 1);
    g_scan     = ini_int("Video", "Scanlines", 0);
    g_scan_str = ini_int("Video", "ScanlineStrength", 50);
    g_scan_gap = ini_int("Video", "ScanlineSpacing", 4);
    g_scan_thick = ini_int("Video", "ScanlineThickness", 2);
    g_scan_vert = ini_int("Video", "ScanlineDirection", 0) != 0;
    if (g_scan_str > 100) g_scan_str = 100;
    if (g_scan_gap < 2) g_scan_gap = 2;
    if (g_scan_gap > 64) g_scan_gap = 64;
    if (g_scan_thick < 1) g_scan_thick = 1;
    if (g_scan_thick > g_scan_gap - 1) g_scan_thick = g_scan_gap - 1;
    g_logjvs   = ini_int("Debug", "LogJVS", 0);
    g_crashlog = ini_int("Debug", "CrashLog", 1);
    if (g_crashlog) { AddVectoredExceptionHandler(1, crash_veh); SetUnhandledExceptionFilter(crash_uef); }
    g_english  = ini_int("Text", "English", 1);
    g_gamepid  = GetCurrentProcessId();
    load_input_config();
    /* joystick scan is deferred to the first input poll: WinMM joy* calls are not safe under the loader lock in DllMain */
    g_joyid[0] = g_joyid[1] = (UINT)-1; g_joyscan = GetTickCount() - 10000;
    logf_("gwg_shim: dir %s, save %s, windowed %d, joysticks %d/%d\n",
          g_dir, g_savedir, g_windowed, (int)g_joyid[0], (int)g_joyid[1]);

    HOOK("KERNEL32.dll", CreateFileA);
    HOOK("KERNEL32.dll", WriteFile);
    HOOK("KERNEL32.dll", ReadFile);
    HOOK("KERNEL32.dll", CloseHandle);
    HOOK("KERNEL32.dll", FindFirstFileA);
    HOOK("KERNEL32.dll", GetDriveTypeA);
    HOOKN("KERNEL32.dll", SetupComm);
    HOOKN("KERNEL32.dll", GetCommState);
    HOOKN("KERNEL32.dll", SetCommState);
    HOOKN("KERNEL32.dll", SetCommMask);
    HOOKN("KERNEL32.dll", GetCommTimeouts);
    HOOKN("KERNEL32.dll", SetCommTimeouts);
    HOOKN("KERNEL32.dll", EscapeCommFunction);
    HOOKN("KERNEL32.dll", GetCommModemStatus);
    HOOKN("KERNEL32.dll", ClearCommError);
    HOOK("d3d8.dll", Direct3DCreate8);
    patch_language(g_english);
    patch_testmode_exit();
}

/* ================================================================== */
/* dinput8 proxy                                                       */
/* ================================================================== */
typedef HRESULT (WINAPI *DI8Create_t)(HINSTANCE, DWORD, REFIID, LPVOID *, LPUNKNOWN);
static DI8Create_t pRealDI8Create;

__declspec(dllexport) HRESULT WINAPI DirectInput8Create(HINSTANCE inst, DWORD ver, REFIID riid, LPVOID *out, LPUNKNOWN outer)
{
    if (!pRealDI8Create) {
        char path[MAX_PATH];
        GetSystemDirectoryA(path, sizeof path);   /* SysWOW64 for this 32-bit process */
        strcat(path, "\\dinput8.dll");
        HMODULE real = LoadLibraryA(path);
        if (real) pRealDI8Create = (DI8Create_t)GetProcAddress(real, "DirectInput8Create");
        if (!pRealDI8Create) return E_FAIL;
    }
    return pRealDI8Create(inst, ver, riid, out, outer);
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID res)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        InitializeCriticalSection(&g_logcs);
        InitializeCriticalSection(&g_jvscs);
        install();
    } else if (reason == DLL_PROCESS_DETACH && g_crashlog) {
        logf_("shim unloaded: process %s\n", res ? "is exiting" : "released the DLL");
    }
    return TRUE;
}
