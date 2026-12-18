/*
 * comtrace — logs which COM objects game.exe creates (CoCreateInstance) and, for the
 * DirectMusic loader, every object it asks for, to see how music is fed to DirectMusic
 * (360 port study). Enabled with [Debug] TraceCOM=1 in gwg_shim.ini; output goes to
 * gwg_shim.log. Observes only: every call is passed through unchanged.
 */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <objbase.h>
#include <dmusici.h>
#include <stdio.h>

void shim_log(const char *fmt, ...);
int shim_hook_iat(const char *dll, const char *fn, void *hook, void **orig);

static void guid_str(REFGUID g, char *out)
{
    sprintf(out, "%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X", (unsigned long)g->Data1, g->Data2, g->Data3,
            g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
}

/* IDirectMusicLoader(8): QueryInterface, AddRef, Release, GetObject, SetObject, SetSearchDirectory,
   ScanDirectory, CacheObject, ReleaseObject, ClearCache, EnableCache, EnumObject */
typedef HRESULT (STDMETHODCALLTYPE *GetObject_t)(void *, DMUS_OBJECTDESC *, REFIID, void **);
typedef HRESULT (STDMETHODCALLTYPE *SetSearchDirectory_t)(void *, REFGUID, WCHAR *, BOOL);
static GetObject_t oGetObject;
static SetSearchDirectory_t oSetSearchDirectory;

static HRESULT STDMETHODCALLTYPE tGetObject(void *self, DMUS_OBJECTDESC *d, REFIID riid, void **out)
{
    char cls[40] = "", name[MAX_PATH] = "";
    if (d) {
        if (d->dwValidData & DMUS_OBJ_CLASS) guid_str(&d->guidClass, cls);
        if (d->dwValidData & (DMUS_OBJ_FILENAME | DMUS_OBJ_FULLPATH))
            WideCharToMultiByte(CP_ACP, 0, d->wszFileName, -1, name, sizeof name, NULL, NULL);
        else if (d->dwValidData & DMUS_OBJ_NAME)
            WideCharToMultiByte(CP_ACP, 0, d->wszName, -1, name, sizeof name, NULL, NULL);
    }
    HRESULT hr = oGetObject(self, d, riid, out);
    shim_log("dmusic: GetObject valid %08lX class %s file/name \"%s\" memory %s len %lu -> %08lX\n",
             d ? (unsigned long)d->dwValidData : 0, cls, name,
             d && (d->dwValidData & DMUS_OBJ_MEMORY) ? "yes" : "no",
             d && (d->dwValidData & DMUS_OBJ_MEMORY) ? (unsigned long)d->llMemLength : 0, (unsigned long)hr);
    if (d && (d->dwValidData & DMUS_OBJ_MEMORY) && d->pbMemData && d->llMemLength >= 12)
        shim_log("dmusic:   data starts %.4s .... %.4s\n", (const char *)d->pbMemData, (const char *)d->pbMemData + 8);
    return hr;
}

static HRESULT STDMETHODCALLTYPE tSetSearchDirectory(void *self, REFGUID cls, WCHAR *dir, BOOL clear)
{
    char path[MAX_PATH] = "";
    if (dir) WideCharToMultiByte(CP_ACP, 0, dir, -1, path, sizeof path, NULL, NULL);
    shim_log("dmusic: SetSearchDirectory \"%s\"\n", path);
    return oSetSearchDirectory(self, cls, dir, clear);
}

static void patch_slot(void **slot, void *val)
{
    DWORD old;
    VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old);
    *slot = val;
    VirtualProtect(slot, sizeof(void *), old, &old);
}

static HRESULT (WINAPI *oCoCreateInstance)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID *);

static HRESULT WINAPI hCoCreateInstance(REFCLSID cls, LPUNKNOWN outer, DWORD ctx, REFIID riid, LPVOID *out)
{
    char c[40], i[40];
    guid_str(cls, c); guid_str(riid, i);
    HRESULT hr = oCoCreateInstance(cls, outer, ctx, riid, out);
    shim_log("com: CoCreateInstance clsid %s iid %s -> %08lX\n", c, i, (unsigned long)hr);
    if (SUCCEEDED(hr) && out && *out && IsEqualGUID(cls, &CLSID_DirectMusicLoader) && !oGetObject) {
        void **vt = *(void ***)*out;
        oGetObject = (GetObject_t)vt[3];
        oSetSearchDirectory = (SetSearchDirectory_t)vt[5];
        patch_slot(&vt[3], (void *)tGetObject);
        patch_slot(&vt[5], (void *)tSetSearchDirectory);
    }
    return hr;
}

void comtrace_install(void)
{
    if (!shim_hook_iat("ole32.dll", "CoCreateInstance", (void *)hCoCreateInstance, (void **)&oCoCreateInstance))
        shim_log("com: CoCreateInstance import not found\n");
}
