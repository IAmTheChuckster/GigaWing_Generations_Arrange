/*
 * d3dtrace — measures how game.exe uses Direct3D 8, to size a port to another GPU (360 study).
 * Enabled with [Debug] TraceD3D=1 in gwg_shim.ini. Every 600 frames it rewrites
 * gwg_d3dtrace.txt next to game.exe with:
 *   - call counts for every IDirect3DDevice8 method
 *   - every distinct render state / texture stage state value set
 *   - texture formats/sizes, vertex formats (FVF) and vertex/pixel shader creation
 * It only observes: every call is passed through unchanged.
 */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <d3d8.h>
#include <stdio.h>
#include <string.h>

#define NMETHODS 97
static const char *const NAMES[NMETHODS] = {
    "QueryInterface", "AddRef", "Release", "TestCooperativeLevel", "GetAvailableTextureMem",
    "ResourceManagerDiscardBytes", "GetDirect3D", "GetDeviceCaps", "GetDisplayMode", "GetCreationParameters",
    "SetCursorProperties", "SetCursorPosition", "ShowCursor", "CreateAdditionalSwapChain", "Reset", "Present",
    "GetBackBuffer", "GetRasterStatus", "SetGammaRamp", "GetGammaRamp", "CreateTexture", "CreateVolumeTexture",
    "CreateCubeTexture", "CreateVertexBuffer", "CreateIndexBuffer", "CreateRenderTarget",
    "CreateDepthStencilSurface", "CreateImageSurface", "CopyRects", "UpdateTexture", "GetFrontBuffer",
    "SetRenderTarget", "GetRenderTarget", "GetDepthStencilSurface", "BeginScene", "EndScene", "Clear",
    "SetTransform", "GetTransform", "MultiplyTransform", "SetViewport", "GetViewport", "SetMaterial",
    "GetMaterial", "SetLight", "GetLight", "LightEnable", "GetLightEnable", "SetClipPlane", "GetClipPlane",
    "SetRenderState", "GetRenderState", "BeginStateBlock", "EndStateBlock", "ApplyStateBlock",
    "CaptureStateBlock", "DeleteStateBlock", "CreateStateBlock", "SetClipStatus", "GetClipStatus",
    "GetTexture", "SetTexture", "GetTextureStageState", "SetTextureStageState", "ValidateDevice", "GetInfo",
    "SetPaletteEntries", "GetPaletteEntries", "SetCurrentTexturePalette", "GetCurrentTexturePalette",
    "DrawPrimitive", "DrawIndexedPrimitive", "DrawPrimitiveUP", "DrawIndexedPrimitiveUP", "ProcessVertices",
    "CreateVertexShader", "SetVertexShader", "GetVertexShader", "DeleteVertexShader",
    "SetVertexShaderConstant", "GetVertexShaderConstant", "GetVertexShaderDeclaration",
    "GetVertexShaderFunction", "SetStreamSource", "GetStreamSource", "SetIndices", "GetIndices",
    "CreatePixelShader", "SetPixelShader", "GetPixelShader", "DeletePixelShader", "SetPixelShaderConstant",
    "GetPixelShaderConstant", "GetPixelShaderFunction", "DrawRectPatch", "DrawTriPatch", "DeletePatch",
};

static volatile LONG g_count[NMETHODS];
static void *g_orig[NMETHODS];
static char g_path[MAX_PATH];
static CRITICAL_SECTION g_cs;

/* distinct (kind, a, b, c) tuples: kind 0 = render state, 1 = texture stage state,
   2 = texture (w, h, fmt), 3 = FVF / vertex shader handle, 4 = draw primitive type,
   5 = vertex buffer (size, fvf, pool), 6 = vertex shader created, 7 = pixel shader created */
#define NSET 8192
static struct { DWORD kind, a, b, c, n; } g_set[NSET];
static int g_nset;

static void note(DWORD kind, DWORD a, DWORD b, DWORD c)
{
    EnterCriticalSection(&g_cs);
    for (int i = 0; i < g_nset; i++)
        if (g_set[i].kind == kind && g_set[i].a == a && g_set[i].b == b && g_set[i].c == c) {
            g_set[i].n++; LeaveCriticalSection(&g_cs); return;
        }
    if (g_nset < NSET) { g_set[g_nset].kind = kind; g_set[g_nset].a = a; g_set[g_nset].b = b;
                         g_set[g_nset].c = c; g_set[g_nset].n = 1; g_nset++; }
    LeaveCriticalSection(&g_cs);
}

static void dump(void)
{
    FILE *f = fopen(g_path, "w");
    if (!f) return;
    fprintf(f, "# IDirect3DDevice8 call counts (method index, name, calls)\n");
    for (int i = 0; i < NMETHODS; i++)
        if (g_count[i]) fprintf(f, "call %2d %-28s %ld\n", i, NAMES[i], (long)g_count[i]);
    static const char *const KIND[] = { "renderstate", "tss", "texture", "vshader", "drawprim",
                                        "vbuffer", "createvs", "createps" };
    fprintf(f, "\n# distinct values: kind a b c (times seen)\n");
    EnterCriticalSection(&g_cs);
    for (int k = 0; k < 8; k++)
        for (int i = 0; i < g_nset; i++)
            if (g_set[i].kind == (DWORD)k)
                fprintf(f, "%-11s %lu %lu %lu (%lu)\n", KIND[k], (unsigned long)g_set[i].a,
                        (unsigned long)g_set[i].b, (unsigned long)g_set[i].c, (unsigned long)g_set[i].n);
    LeaveCriticalSection(&g_cs);
    fclose(f);
}

/* ---- specific wrappers (they call through g_orig, i.e. the real method) ---- */
#define ORIG(idx, type) ((type)g_orig[idx])

static HRESULT STDMETHODCALLTYPE tPresent(IDirect3DDevice8 *d, const RECT *a, const RECT *b, HWND w, const RGNDATA *r)
{
    if (g_count[15] % 600 == 0) dump();
    return ORIG(15, HRESULT (STDMETHODCALLTYPE *)(IDirect3DDevice8 *, const RECT *, const RECT *, HWND, const RGNDATA *))(d, a, b, w, r);
}
static HRESULT STDMETHODCALLTYPE tCreateTexture(IDirect3DDevice8 *d, UINT w, UINT h, UINT lv, DWORD use, D3DFORMAT fmt, D3DPOOL pool, IDirect3DTexture8 **t)
{
    note(2, w, h, fmt);
    return ORIG(20, HRESULT (STDMETHODCALLTYPE *)(IDirect3DDevice8 *, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture8 **))(d, w, h, lv, use, fmt, pool, t);
}
static HRESULT STDMETHODCALLTYPE tCreateVertexBuffer(IDirect3DDevice8 *d, UINT len, DWORD use, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer8 **vb)
{
    note(5, len, fvf, pool);
    return ORIG(23, HRESULT (STDMETHODCALLTYPE *)(IDirect3DDevice8 *, UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer8 **))(d, len, use, fvf, pool, vb);
}
static HRESULT STDMETHODCALLTYPE tSetRenderState(IDirect3DDevice8 *d, D3DRENDERSTATETYPE s, DWORD v)
{
    note(0, s, v, 0);
    return ORIG(50, HRESULT (STDMETHODCALLTYPE *)(IDirect3DDevice8 *, D3DRENDERSTATETYPE, DWORD))(d, s, v);
}
static HRESULT STDMETHODCALLTYPE tSetTextureStageState(IDirect3DDevice8 *d, DWORD st, D3DTEXTURESTAGESTATETYPE s, DWORD v)
{
    note(1, st, s, v);
    return ORIG(63, HRESULT (STDMETHODCALLTYPE *)(IDirect3DDevice8 *, DWORD, D3DTEXTURESTAGESTATETYPE, DWORD))(d, st, s, v);
}
static HRESULT STDMETHODCALLTYPE tDrawPrimitive(IDirect3DDevice8 *d, D3DPRIMITIVETYPE t, UINT a, UINT b)
{
    note(4, 70, t, 0);
    return ORIG(70, HRESULT (STDMETHODCALLTYPE *)(IDirect3DDevice8 *, D3DPRIMITIVETYPE, UINT, UINT))(d, t, a, b);
}
static HRESULT STDMETHODCALLTYPE tDrawIndexedPrimitive(IDirect3DDevice8 *d, D3DPRIMITIVETYPE t, UINT a, UINT b, UINT c, UINT e)
{
    note(4, 71, t, 0);
    return ORIG(71, HRESULT (STDMETHODCALLTYPE *)(IDirect3DDevice8 *, D3DPRIMITIVETYPE, UINT, UINT, UINT, UINT))(d, t, a, b, c, e);
}
static HRESULT STDMETHODCALLTYPE tDrawPrimitiveUP(IDirect3DDevice8 *d, D3DPRIMITIVETYPE t, UINT n, const void *v, UINT s)
{
    note(4, 72, t, s);
    return ORIG(72, HRESULT (STDMETHODCALLTYPE *)(IDirect3DDevice8 *, D3DPRIMITIVETYPE, UINT, const void *, UINT))(d, t, n, v, s);
}
static HRESULT STDMETHODCALLTYPE tDrawIndexedPrimitiveUP(IDirect3DDevice8 *d, D3DPRIMITIVETYPE t, UINT a, UINT b, UINT c, const void *i, D3DFORMAT f, const void *v, UINT s)
{
    note(4, 73, t, s);
    return ORIG(73, HRESULT (STDMETHODCALLTYPE *)(IDirect3DDevice8 *, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void *, D3DFORMAT, const void *, UINT))(d, t, a, b, c, i, f, v, s);
}
/* Appends each created shader's declaration and token stream, as hex words, to gwg_shaders.txt next to the trace. */
static void dump_shader(const char *kind, const DWORD *decl, const DWORD *fn, DWORD len)
{
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s", g_path);
    char *slash = strrchr(path, '\\');
    snprintf(slash ? slash + 1 : path, MAX_PATH - (slash ? (slash - path) : 0) - 1, "gwg_shaders.txt");
    EnterCriticalSection(&g_cs);
    FILE *f = fopen(path, "a");
    if (f) {
        fprintf(f, "%s fn", kind);
        for (DWORD i = 0; fn && i <= len; i++) fprintf(f, " %08lX", (unsigned long)fn[i]);
        fprintf(f, "\n");
        if (decl) {
            fprintf(f, "%s decl", kind);
            for (DWORD i = 0; i < 64; i++) { fprintf(f, " %08lX", (unsigned long)decl[i]); if (decl[i] == 0xFFFFFFFFu) break; }
            fprintf(f, "\n");
        }
        fclose(f);
    }
    LeaveCriticalSection(&g_cs);
}
static HRESULT STDMETHODCALLTYPE tCreateVertexShader(IDirect3DDevice8 *d, const DWORD *decl, const DWORD *fn, DWORD *h, DWORD use)
{
    DWORD len = 0;
    if (fn) while (fn[len] != 0x0000FFFF && len < 4096) len++;   /* D3DVS_END */
    note(6, fn ? 1 : 0, len, fn ? fn[0] : 0);                     /* fn[0] = version token */
    dump_shader("vs", decl, fn, len);
    return ORIG(75, HRESULT (STDMETHODCALLTYPE *)(IDirect3DDevice8 *, const DWORD *, const DWORD *, DWORD *, DWORD))(d, decl, fn, h, use);
}
static HRESULT STDMETHODCALLTYPE tSetVertexShader(IDirect3DDevice8 *d, DWORD h)
{
    note(3, h, 0, 0);
    return ORIG(76, HRESULT (STDMETHODCALLTYPE *)(IDirect3DDevice8 *, DWORD))(d, h);
}
static HRESULT STDMETHODCALLTYPE tCreatePixelShader(IDirect3DDevice8 *d, const DWORD *fn, DWORD *h)
{
    DWORD len = 0;
    if (fn) while (fn[len] != 0x0000FFFF && len < 4096) len++;
    note(7, len, fn ? fn[0] : 0, 0);
    dump_shader("ps", NULL, fn, len);
    return ORIG(87, HRESULT (STDMETHODCALLTYPE *)(IDirect3DDevice8 *, const DWORD *, DWORD *))(d, fn, h);
}

static const struct { int idx; void *fn; } SPECIAL[] = {
    { 15, (void *)tPresent }, { 20, (void *)tCreateTexture }, { 23, (void *)tCreateVertexBuffer },
    { 50, (void *)tSetRenderState }, { 63, (void *)tSetTextureStageState }, { 70, (void *)tDrawPrimitive },
    { 71, (void *)tDrawIndexedPrimitive }, { 72, (void *)tDrawPrimitiveUP },
    { 73, (void *)tDrawIndexedPrimitiveUP }, { 75, (void *)tCreateVertexShader },
    { 76, (void *)tSetVertexShader }, { 87, (void *)tCreatePixelShader },
};

/* Replace every vtable slot with "inc dword [g_count+i*4]; jmp [g_orig+i*4]". Slots with a
   specific wrapper keep the wrapper as their target, so the count still happens first. */
void d3dtrace_install(IDirect3DDevice8 *dev, const char *dir)
{
    static int done;
    if (done || !dev) return;
    done = 1;
    InitializeCriticalSection(&g_cs);
    snprintf(g_path, sizeof g_path, "%sgwg_d3dtrace.txt", dir);

    void **vt = *(void ***)dev;
    BYTE *thunks = VirtualAlloc(NULL, NMETHODS * 12, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!thunks) return;
    DWORD old;
    VirtualProtect(vt, NMETHODS * sizeof(void *), PAGE_READWRITE, &old);
    for (int i = 0; i < NMETHODS; i++) {
        void *target = vt[i];
        g_orig[i] = vt[i];
        for (unsigned k = 0; k < sizeof SPECIAL / sizeof SPECIAL[0]; k++)
            if (SPECIAL[k].idx == i) target = SPECIAL[k].fn;
        static void *g_target[NMETHODS];
        g_target[i] = target;
        BYTE *t = thunks + i * 12;
        t[0] = 0xFF; t[1] = 0x05; *(DWORD *)(t + 2) = (DWORD)&g_count[i];   /* inc dword [abs] */
        t[6] = 0xFF; t[7] = 0x25; *(DWORD *)(t + 8) = (DWORD)&g_target[i];  /* jmp dword [abs] */
        vt[i] = t;
    }
    VirtualProtect(vt, NMETHODS * sizeof(void *), old, &old);
    FlushInstructionCache(GetCurrentProcess(), thunks, NMETHODS * 12);
}
