// Direct3D 8 for the translated game. The game talks to COM objects living in guest memory: [vtable pointer][object
// index]; the vtables hold stand-in addresses (platform.h: gwg_stub) that land in the functions below. This slice is
// the object layer: devices, textures, buffers, surfaces and shaders exist and keep their data (so the game can lock
// and fill them), every state call is recorded, and Clear/Present drive the display. Drawing itself (shader
// translation to Xenos, vertex and texture upload) comes next; draws are counted for now.
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xsdk/log.h>
#include <xsdk/gpu.h>
#include <xsdk/shader.h>
#include <xsdk/texture.h>
#include <xsdk/xsc.h>

#include "d3dshader.h"
#include "settings.h"
#include "platform.h"

#define S_OK 0
#define E_FAIL 0x80004005u
#define E_NOINTERFACE 0x80004002u
#define D3DERR_NOTAVAILABLE 0x8876086Au
#define D3DERR_INVALIDCALL 0x8876086Cu

enum { I_D3D8, I_DEV, I_TEX, I_VB, I_IB, I_SURF, I_SWAP, NI };
#define IFACE_IDirect3D8 I_D3D8
#define IFACE_IDirect3DDevice8 I_DEV
#define IFACE_IDirect3DTexture8 I_TEX
#define IFACE_IDirect3DVertexBuffer8 I_VB
#define IFACE_IDirect3DIndexBuffer8 I_IB
#define IFACE_IDirect3DSurface8 I_SURF
#define IFACE_IDirect3DSwapChain8 I_SWAP

#define ARG(n) gwg_arg(n)
#define G(a) gwg_get32(a)
#define P(a, v) gwg_put32((a), (v))

// ---- formats ------------------------------------------------------------------------------------------------------
enum { F_A8R8G8B8 = 21, F_X8R8G8B8 = 22, F_R5G6B5 = 23, F_X1R5G5B5 = 24, F_A1R5G5B5 = 25, F_A4R4G4B4 = 26, F_A8 = 28, F_L8 = 50, F_A8L8 = 51,
	F_D16 = 80, F_D24S8 = 75, F_DXT1 = 0x31545844, F_DXT3 = 0x33545844, F_DXT5 = 0x35545844 };

static u32 fmt_bits(u32 f)
{
	switch (f) {
	case F_A8R8G8B8: case F_X8R8G8B8: case 71: case 77: return 32;
	case F_R5G6B5: case F_X1R5G5B5: case F_A1R5G5B5: case F_A4R4G4B4: case F_A8L8: case F_D16: return 16;
	case F_A8: case F_L8: return 8;
	case F_DXT1: return 4;
	case F_DXT3: case F_DXT5: return 8;
	default: return 32;
	}
}
static bool fmt_block(u32 f) { return f == F_DXT1 || f == F_DXT3 || f == F_DXT5; }
static u32 level_pitch(u32 f, u32 w) { return fmt_block(f) ? ((w + 3) / 4) * (fmt_bits(f) * 2) : (w * fmt_bits(f) + 7) / 8; }
static u32 level_bytes(u32 f, u32 w, u32 h) { return level_pitch(f, w) * (fmt_block(f) ? (h + 3) / 4 : h); }

// ---- objects ------------------------------------------------------------------------------------------------------
#define MAX_LEVELS 12
typedef struct {
	bool used;
	u8 kind;
	u32 refs, guest;
	u32 data, size;                   // VB / IB: guest storage
	u32 fvf, format, usage, pool;
	u32 w, h, levels;                 // textures and surfaces
	u32 level_data[MAX_LEVELS];
	u32 parent, level;                // a surface level of a texture
	XsdkTexture xt; bool xt_ready, dirty;     // the console's copy, made on first use and refreshed after a Lock
} obj_t;
#define MAX_OBJS 8192
static obj_t objs[MAX_OBJS];
static u32 vtable[NI];
static u32 live_objects;

static obj_t *obj_of(u32 guest) { return guest ? &objs[G(guest + 4)] : NULL; }
static u32 obj_new(int kind)
{
	for (u32 i = 1; i < MAX_OBJS; i++) {
		if (objs[i].used) continue;
		const u32 g = gwg_alloc(16);
		if (!g) return 0;
		memset(&objs[i], 0, sizeof objs[i]);
		objs[i].used = true; objs[i].kind = (u8)kind; objs[i].refs = 1; objs[i].guest = g;
		P(g, vtable[kind]); P(g + 4, i); P(g + 8, 0); P(g + 12, 0);
		live_objects++;
		return g;
	}
	return 0;
}
static void obj_addref(u32 guest) { if (guest) obj_of(guest)->refs++; }
static void obj_release(u32 guest);
static u32 gpu_tex_bytes, gpu_tex_peak, gpu_tex_count;       // console-side texture memory alive now, its peak, and the texture count
static void obj_free(obj_t *o)
{
	if (o->kind == I_VB || o->kind == I_IB) gwg_free(o->data);
	if (o->kind == I_TEX && o->xt_ready) { gpu_tex_bytes -= o->xt.size_bytes; gpu_tex_count--; xsdk_texture_free(&o->xt); }
	if (o->kind == I_TEX) for (u32 l = 0; l < o->levels; l++) gwg_free(o->level_data[l]);
	if (o->kind == I_SURF && o->parent) obj_release(o->parent);
	else if (o->kind == I_SURF && o->data) gwg_free(o->data);
	gwg_free(o->guest);
	o->used = false;
	live_objects--;
}
static void obj_release(u32 guest)
{
	if (!guest) return;
	obj_t *o = obj_of(guest);
	if (o->refs && --o->refs == 0) obj_free(o);
}
static void set_ref(u32 *slot, u32 guest) { obj_addref(guest); obj_release(*slot); *slot = guest; }

// ---- the device ---------------------------------------------------------------------------------------------------
typedef struct shader_s { u32 *tokens; u32 count; uint8_t *container; size_t container_bytes; d3dsh_info info; int translated; u32 decl[64]; u32 decl_count; XsdkShader xs; int loaded;
	u32 block_reg, block_regs; u32 sampler_slot[4]; u32 nlits; struct { u32 reg; float v[4]; } lits[16]; const void *bound_ps; u32 bound_stride; u32 alpha_func; struct shader_s *alpha[8]; } shader_t;
#define MAX_SHADERS 256
static struct {
	u32 self;                           // guest address of the device object
	u32 w, h, back_format, depth_format;
	u32 rs[256], tss[8][40];
	u32 tex[8], stream_vb[16], stream_stride[16], ib, base_vertex, vs, ps;
	float vsc[96][4], psc[8][4];
	u32 viewport[6];
	u32 rt, zs, back_rt;                  // the surfaces drawn to now, and the back buffer itself
	u32 clear_argb, edram_clear;
	bool in_scene;
	u32 frames, draws, prims, clears, clear_mismatch, scenes;
	u32 draws_by_type[8];
} dev;
#define POOL_BYTES (16u << 20)
void gwg_d3d8_memory(u32 *bytes, u32 *peak, u32 *count, u32 *pool) { *bytes = gpu_tex_bytes; *peak = gpu_tex_peak; *count = gpu_tex_count; *pool = POOL_BYTES; }
// cur_tex: the render-target texture the open eDRAM target will be resolved into (0 while it is the back buffer); frame_open:
// the frame's pool has been reset; rt_clear: a Clear(TARGET) on a render-target texture still to be applied
static struct { volatile uint32_t *mem; u32 used; bool ready, target_set, frame_open, rt_clear; u32 w, h, cur_tex, rt_clear_argb; } gpu;
static void (*present_hook)(u32 clear_argb);
static shader_t vshaders[MAX_SHADERS], pshaders[MAX_SHADERS];

void gwg_d3d8_set_present_hook(void (*hook)(u32 clear_argb)) { present_hook = hook; }
void gwg_d3d8_stats(u32 *frames, u32 *draws, u32 *prims) { *frames = dev.frames; *draws = dev.draws; *prims = dev.prims; }

// ---- unimplemented methods are traced once and succeed ------------------------------------------------------------
static u32 unimplemented(const char *name)
{
	static const char *seen[512];
	static u32 nseen;
	for (u32 i = 0; i < nseen; i++) if (seen[i] == name) return S_OK;
	if (nseen < 512) seen[nseen++] = name;
	xsdk_log_write("d3d8: %s is not implemented (returning S_OK)", name);
	return S_OK;
}
#define X(i, s, m, a) __attribute__((unused)) static u32 dflt_##i##_##m(void) { return unimplemented(#i "::" #m); }
#include "d3d8_methods.h"
#undef X

// ---- IUnknown -----------------------------------------------------------------------------------------------------
static u32 m_QueryInterface(void) { const u32 out = ARG(2); if (!out) return E_NOINTERFACE; P(out, ARG(0)); obj_addref(ARG(0)); return S_OK; }
static u32 m_AddRef(void) { obj_t *o = obj_of(ARG(0)); return ++o->refs; }
static u32 m_Release(void) { obj_t *o = obj_of(ARG(0)); const u32 r = o->refs - 1; obj_release(ARG(0)); return r; }

// ---- IDirect3D8 ---------------------------------------------------------------------------------------------------
static u32 d3d_GetAdapterCount(void) { return 1; }
static u32 d3d_GetAdapterIdentifier(void)
{
	const u32 id = ARG(3);
	if (!id) return D3DERR_INVALIDCALL;
	memset(gwg_guest() + id, 0, 1068);
	memcpy(gwg_guest() + id, "xenos", 6);
	memcpy(gwg_guest() + id + 512, "Xbox 360 Xenos (Direct3D 8 layer)", 34);
	P(id + 1032, 0x1002); P(id + 1036, 0x5821);
	return S_OK;
}
// the modes of a 1280x720 display and the usual smaller ones, in both formats the game may ask for
static const u32 mode_size[][2] = { { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1280, 720 }, { 1280, 1024 } };
#define NMODES (2 * (sizeof mode_size / sizeof mode_size[0]))
static u32 d3d_GetAdapterModeCount(void) { return NMODES; }
static u32 d3d_EnumAdapterModes(void)
{
	const u32 mode = ARG(2), out = ARG(3);
	if (mode >= NMODES || !out) return D3DERR_INVALIDCALL;
	const u32 n = NMODES / 2;
	P(out, mode_size[mode % n][0]); P(out + 4, mode_size[mode % n][1]); P(out + 8, 60); P(out + 12, mode < n ? F_X8R8G8B8 : F_R5G6B5);
	return S_OK;
}
static u32 d3d_GetAdapterDisplayMode(void)
{
	const u32 out = ARG(2);
	P(out, 1280); P(out + 4, 720); P(out + 8, 60); P(out + 12, F_X8R8G8B8);
	return S_OK;
}
static u32 d3d_CheckDeviceFormat(void)
{
	const u32 f = ARG(6);                     // CheckFormat (this, adapter, type, adapter format, usage, resource type, format)
	switch (f) {
	case F_A8R8G8B8: case F_X8R8G8B8: case F_R5G6B5: case F_X1R5G5B5: case F_A1R5G5B5: case F_A4R4G4B4: case F_A8: case F_L8: case F_A8L8:
	case F_D16: case F_D24S8: case F_DXT1: case F_DXT3: case F_DXT5: return S_OK;
	default: return D3DERR_NOTAVAILABLE;
	}
}
static u32 d3d_CheckDeviceMultiSampleType(void) { return ARG(5) ? D3DERR_NOTAVAILABLE : S_OK; }
static u32 d3d_GetAdapterMonitor(void) { return 1; }
static void fill_caps(u32 c)
{
	memset(gwg_guest() + c, 0, 212);
	P(c + 0, 1);                              // D3DDEVTYPE_HAL
	P(c + 28, 0x1F0050 | 0x20000);            // DevCaps: hardware transform, textures in video memory
	P(c + 60, 0x4 | 0x40 | 0x8000 | 0x10);    // TextureCaps: alpha, perspective, ...
	P(c + 88, 4096); P(c + 92, 4096); P(c + 100, 4096);
	P(c + 148, 8); P(c + 152, 8); P(c + 160, 8);
	P(c + 180, 0xFFFFF); P(c + 184, 0xFFFFF); P(c + 188, 16); P(c + 192, 255);
	P(c + 196, 0xFFFE0101); P(c + 200, 96); P(c + 204, 0xFFFF0101); P(c + 208, 0x41000000);
	P(c + 20, 0x80000001u);                   // presentation intervals: immediate and one
}
static u32 d3d_GetDeviceCaps(void) { if (!ARG(3)) return D3DERR_INVALIDCALL; fill_caps(ARG(3)); return S_OK; }
static u32 d3d_CreateDevice(void)
{
	const u32 pp = ARG(5), out = ARG(6);
	if (!pp || !out) return D3DERR_INVALIDCALL;
	const u32 g = obj_new(I_DEV);
	if (!g) return E_FAIL;
	memset(&dev, 0, sizeof dev);
	dev.self = g;
	dev.w = G(pp) ? G(pp) : 640; dev.h = G(pp + 4) ? G(pp + 4) : 480;
	dev.back_format = G(pp + 8); dev.depth_format = G(pp + 36);
	dev.clear_argb = dev.edram_clear = 0xFF000000u;
	dev.viewport[2] = dev.w; dev.viewport[3] = dev.h; dev.viewport[5] = 0x3F800000;
	dev.rs[7] = 1; dev.rs[14] = 1; dev.rs[19] = 2; dev.rs[20] = 1; dev.rs[22] = 3; dev.rs[23] = 4; dev.rs[25] = 8; dev.rs[168] = 0xF; dev.rs[171] = 1;   // D3D8's defaults
	// the back buffer and depth surfaces
	dev.rt = obj_new(I_SURF); dev.back_rt = dev.rt;
	obj_t *rt = obj_of(dev.rt); rt->w = dev.w; rt->h = dev.h; rt->format = dev.back_format; rt->usage = 1;
	if (G(pp + 32)) {
		dev.zs = obj_new(I_SURF);
		obj_t *zs = obj_of(dev.zs); zs->w = dev.w; zs->h = dev.h; zs->format = dev.depth_format; zs->usage = 2;
	}
	xsdk_log_write("d3d8: CreateDevice %ux%u back %u depth %u", (unsigned)dev.w, (unsigned)dev.h, (unsigned)dev.back_format, (unsigned)dev.depth_format);
	P(out, g);
	return S_OK;
}

// ---- IDirect3DDevice8: frame ----------------------------------------------------------------------------------------
static u32 dev_TestCooperativeLevel(void) { return S_OK; }
static u32 dev_GetAvailableTextureMem(void) { return 256u << 20; }
static u32 dev_GetDeviceCaps(void) { if (!ARG(1)) return D3DERR_INVALIDCALL; fill_caps(ARG(1)); return S_OK; }
static u32 dev_GetDisplayMode(void) { const u32 o = ARG(1); P(o, dev.w); P(o + 4, dev.h); P(o + 8, 60); P(o + 12, dev.back_format); return S_OK; }
static u32 dev_Reset(void)
{
	const u32 pp = ARG(1);
	if (pp) { if (G(pp)) dev.w = G(pp); if (G(pp + 4)) dev.h = G(pp + 4); dev.back_format = G(pp + 8); }
	return S_OK;
}
static u32 dev_Present(void)
{
	dev.frames++;
	gpu.target_set = false; gpu.frame_open = false; gpu.cur_tex = 0; gpu.rt_clear = false;
	if (present_hook) { present_hook(dev.clear_argb); dev.edram_clear = dev.clear_argb; }
	return S_OK;
}
static u32 dev_BeginScene(void) { if (dev.in_scene) return D3DERR_INVALIDCALL; dev.in_scene = true; dev.scenes++; return S_OK; }
static u32 dev_EndScene(void) { if (!dev.in_scene) return D3DERR_INVALIDCALL; dev.in_scene = false; return S_OK; }
// The texture behind the surface the game draws to when that is a render-target texture, else 0 (the back buffer).
static u32 rt_texture_of(u32 surface)
{
	const obj_t *s = surface ? obj_of(surface) : NULL;
	if (!s || s->kind != I_SURF || !s->parent) return 0;
	return (obj_of(s->parent)->usage & 1) ? s->parent : 0;
}
static u32 dev_Clear(void)
{
	const u32 flags = ARG(3), color = ARG(4);
	dev.clears++;
	if (rt_texture_of(dev.rt)) {              // a render-target texture: the clear is applied when its eDRAM target is set up
		if (flags & 1) { gpu.rt_clear = true; gpu.rt_clear_argb = color; }
		return S_OK;
	}
	if (flags & 1) {                          // D3DCLEAR_TARGET
		dev.clear_argb = color | 0xFF000000u;
		if (dev.clear_argb != dev.edram_clear) dev.clear_mismatch++;     // the display clears to the previous frame's colour
	}
	return S_OK;
}
static u32 dev_GetBackBuffer(void)
{
	const u32 out = ARG(3);
	if (!out || ARG(1)) return D3DERR_INVALIDCALL;
	obj_addref(dev.back_rt); P(out, dev.back_rt);
	return S_OK;
}
static u32 dev_GetDepthStencilSurface(void)
{
	const u32 out = ARG(1);
	if (!out || !dev.zs) return D3DERR_INVALIDCALL;
	obj_addref(dev.zs); P(out, dev.zs);
	return S_OK;
}
// standalone surfaces: render targets, depth buffers and system-memory images; storage comes on the first lock
static u32 new_surface(u32 w, u32 h, u32 fmt, u32 usage, u32 pool, u32 out)
{
	if (!out || !w || !h) return D3DERR_INVALIDCALL;
	const u32 g = obj_new(I_SURF);
	if (!g) return E_FAIL;
	obj_t *s = obj_of(g);
	s->w = w; s->h = h; s->format = fmt; s->usage = usage; s->pool = pool;
	P(out, g);
	return S_OK;
}
static u32 dev_CreateDepthStencilSurface(void) { return new_surface(ARG(1), ARG(2), ARG(3), 2, 0, ARG(5)); }
static u32 dev_CreateRenderTarget(void) { return new_surface(ARG(1), ARG(2), ARG(3), 1, 0, ARG(6)); }
static u32 dev_CreateImageSurface(void) { return new_surface(ARG(1), ARG(2), ARG(3), 0, 2, ARG(4)); }
static u32 dev_GetRenderTarget(void) { const u32 out = ARG(1); if (!out) return D3DERR_INVALIDCALL; obj_addref(dev.rt); P(out, dev.rt); return S_OK; }
static u32 dev_SetRenderTarget(void)
{
	if (ARG(1)) set_ref(&dev.rt, ARG(1));
	if (ARG(2)) set_ref(&dev.zs, ARG(2));
	if (ARG(1)) {                                  // D3D8 opens the viewport to the whole of the new target
		const obj_t *s = obj_of(dev.rt);
		dev.viewport[0] = dev.viewport[1] = 0; dev.viewport[2] = s->w; dev.viewport[3] = s->h; dev.viewport[4] = 0; dev.viewport[5] = 0x3F800000;
	}
	return S_OK;
}

// ---- state ----------------------------------------------------------------------------------------------------------
static u32 dev_SetRenderState(void) { const u32 s = ARG(1); if (s < 256) dev.rs[s] = ARG(2); return S_OK; }
static u32 dev_GetRenderState(void) { const u32 s = ARG(1); P(ARG(2), s < 256 ? dev.rs[s] : 0); return S_OK; }
static u32 dev_SetTextureStageState(void) { const u32 st = ARG(1), t = ARG(2); if (st < 8 && t < 40) dev.tss[st][t] = ARG(3); return S_OK; }
static u32 dev_GetTextureStageState(void) { const u32 st = ARG(1), t = ARG(2); P(ARG(3), st < 8 && t < 40 ? dev.tss[st][t] : 0); return S_OK; }
static u32 dev_SetTexture(void) { const u32 st = ARG(1); if (st < 8) set_ref(&dev.tex[st], ARG(2)); return S_OK; }
static u32 dev_GetTexture(void) { const u32 st = ARG(1), out = ARG(2); if (st >= 8 || !out) return D3DERR_INVALIDCALL; obj_addref(dev.tex[st]); P(out, dev.tex[st]); return S_OK; }
static u32 dev_SetViewport(void) { const u32 v = ARG(1); for (int i = 0; i < 6; i++) dev.viewport[i] = G(v + 4 * i); return S_OK; }
static u32 dev_GetViewport(void) { const u32 v = ARG(1); for (int i = 0; i < 6; i++) P(v + 4 * i, dev.viewport[i]); return S_OK; }
static u32 dev_SetStreamSource(void) { const u32 s = ARG(1); if (s < 16) { set_ref(&dev.stream_vb[s], ARG(2)); dev.stream_stride[s] = ARG(3); } return S_OK; }
static u32 dev_GetStreamSource(void) { const u32 s = ARG(1); if (s >= 16) return D3DERR_INVALIDCALL; obj_addref(dev.stream_vb[s]); P(ARG(2), dev.stream_vb[s]); P(ARG(3), dev.stream_stride[s]); return S_OK; }
static u32 dev_SetIndices(void) { set_ref(&dev.ib, ARG(1)); dev.base_vertex = ARG(2); return S_OK; }
static u32 dev_GetIndices(void) { obj_addref(dev.ib); P(ARG(1), dev.ib); P(ARG(2), dev.base_vertex); return S_OK; }
static u32 dev_SetVertexShader(void) { dev.vs = ARG(1); return S_OK; }
static u32 dev_GetVertexShader(void) { P(ARG(1), dev.vs); return S_OK; }
static u32 dev_SetPixelShader(void) { dev.ps = ARG(1); return S_OK; }
static u32 dev_GetPixelShader(void) { P(ARG(1), dev.ps); return S_OK; }
static u32 dev_SetVertexShaderConstant(void)
{
	const u32 r = ARG(1), src = ARG(2), n = ARG(3);
	if (r + n > 96) return D3DERR_INVALIDCALL;
	memcpy(dev.vsc[r], gwg_guest() + src, n * 16);       // the floats keep the guest's byte order until a draw converts them
	return S_OK;
}
static u32 dev_SetPixelShaderConstant(void)
{
	const u32 r = ARG(1), src = ARG(2), n = ARG(3);
	if (r + n > 8) return D3DERR_INVALIDCALL;
	memcpy(dev.psc[r], gwg_guest() + src, n * 16);
	return S_OK;
}

// ---- shaders: the token streams are kept for the translator ---------------------------------------------------------
// D3D token stream -> SPIR-V (d3dshader.c) -> Xenos container (xsc, on the console). A shader that fails keeps its handle
// without a container, so the game still runs; the draw path skips it and the reason is logged.
// what a vertex declaration provides, for the shader about to be compiled: which registers, and how many floats each
static u32 pending_declared;
static uint8_t pending_ncomp[16];
static void shader_compile(shader_t *sh, int pixel, int alpha)
{
	sh->info.declared = pixel ? 0 : pending_declared;
	memcpy(sh->info.ncomp, pixel ? (const uint8_t[16]){ 0 } : pending_ncomp, 16);
	static u32 spirv[D3DSH_MAX_WORDS];
	const int words = d3dsh_translate(sh->tokens, sh->count, pixel, alpha, spirv, D3DSH_MAX_WORDS, &sh->info);
	if (words < 0) { xsdk_log_write("d3d8: %s shader not translated: %s", pixel ? "pixel" : "vertex", sh->info.error); return; }
	XsdkXscOptions opt;
	xsdk_xsc_default_options(&opt);
	XsdkXscShader out;
	memset(&out, 0, sizeof out);
	const XsdkXscStatus st = xsdk_xsc_compile(spirv, (size_t)words, &opt, &out);
	if (st != XSDK_XSC_OK) { xsdk_log_write("d3d8: %s shader not compiled: %s", pixel ? "pixel" : "vertex", out.message); xsdk_xsc_free(&out); return; }
	sh->container = malloc(out.container_bytes);
	memcpy(sh->container, out.container, out.container_bytes);
	sh->container_bytes = out.container_bytes;
	sh->translated = 1;
	for (size_t i = 0; i < out.resource_count; i++)
		if (out.resources[i].kind == XSDK_XSC_SAMPLER && out.resources[i].binding < 4) sh->sampler_slot[out.resources[i].binding] = out.resources[i].reg;
		else if (out.resources[i].kind == XSDK_XSC_UNIFORM_BUFFER) { sh->block_reg = out.resources[i].reg; sh->block_regs = out.resources[i].regs; }
	for (size_t i = 0; i < out.need_count && sh->nlits < 16; i++)
		if (out.needs[i].kind == XSDK_XSC_LITERAL) {
			sh->lits[sh->nlits].reg = out.needs[i].reg;
			for (int k = 0; k < 4; k++) sh->lits[sh->nlits].v[k] = (float)out.needs[i].value[k];
			sh->nlits++;
		}
	sh->loaded = xsdk_shader_load(&sh->xs, (const uint32_t *)sh->container, (uint32_t)sh->container_bytes) >= 0;
	if (!sh->loaded) xsdk_log_write("d3d8: xsdk_shader_load refused a %s shader", pixel ? "pixel" : "vertex");
	xsdk_xsc_free(&out);
}
static u32 shader_new(shader_t *table, u32 src_guest, u32 end_token)
{
	for (u32 i = 1; i < MAX_SHADERS; i++) {
		if (table[i].tokens) continue;
		u32 n = 0;
		while (n < 4096 && G(src_guest + 4 * n) != end_token) n++;
		n++;                                                // the end token
		table[i].tokens = malloc(n * 4);
		for (u32 k = 0; k < n; k++) table[i].tokens[k] = G(src_guest + 4 * k);
		table[i].count = n;
		shader_compile(&table[i], table == pshaders, 0);
		return i;
	}
	return 0;
}
// Vertex register n reaches xsc as Location n, which xsc patches as POSITION 0, COLOR 0, then TEXCOORD 0, 1, ...
static void reg_usage(u32 reg, u32 *usage, u32 *index)
{
	if (reg == 0) { *usage = XSDK_USAGE_POSITION; *index = 0; }
	else if (reg == 1) { *usage = XSDK_USAGE_COLOR; *index = 0; }
	else { *usage = XSDK_USAGE_TEXCOORD; *index = reg - 2; }
}
// Lays the vertex shader's inputs out as its declaration says and links it to the pixel shader. 0 on success.
static int shader_bind(shader_t *vs, shader_t *ps, const u32 *stride_override)
{
	static const u8 sizes[8] = { 4, 8, 12, 16, 4, 4, 4, 8 };
	static const u32 formats[8] = { XSDK_VERTEX_FLOAT1, XSDK_VERTEX_FLOAT2, XSDK_VERTEX_FLOAT3, XSDK_VERTEX_FLOAT4,
		XSDK_VERTEX_UBYTE4N, XSDK_VERTEX_UBYTE4, XSDK_VERTEX_SHORT2, XSDK_VERTEX_SHORT4 };
	if (!vs->loaded || !ps->loaded) return -1;
	XsdkVertexElement el[16];
	u32 strides[XSDK_VERTEX_STREAMS] = { 0 }, offsets[XSDK_VERTEX_STREAMS] = { 0 };
	u32 count = 0, stream = 0;
	for (u32 i = 0; i < vs->decl_count; i++) {
		const u32 t = vs->decl[i], kind = t >> 29;
		if (kind == 1) { stream = t & 15; continue; }                    // D3DVSD_STREAM
		if (kind != 2) continue;                                          // D3DVSD_REG only
		const u32 type = (t >> 16) & 15, reg = t & 15;
		if (type > 7 || count >= 16 || stream >= XSDK_VERTEX_STREAMS) return -2;
		XsdkVertexElement *e = &el[count++];
		memset(e, 0, sizeof *e);
		reg_usage(reg, &e->usage, &e->usage_index);
		e->format = formats[type];
		e->stream = stream;
		e->offset_bytes = offsets[stream];
		static const u8 own[4] = { XSDK_COMPONENT_OWN, XSDK_COMPONENT_OWN, XSDK_COMPONENT_OWN, XSDK_COMPONENT_OWN };
		static const u8 bgra[4] = { XSDK_COMPONENT_Z, XSDK_COMPONENT_Y, XSDK_COMPONENT_X, XSDK_COMPONENT_W };   // found by drawing a red, green, blue triangle on Xenia
		memcpy(e->components, type == 4 ? bgra : own, 4);                  // D3DCOLOR 0xAARRGGBB read big-endian
		offsets[stream] += sizes[type];
		strides[stream] = offsets[stream];
	}
	if (stride_override) for (u32 i = 0; i < XSDK_VERTEX_STREAMS; i++) if (stride_override[i]) strides[i] = stride_override[i];
	if (xsdk_shader_set_vertex_layout(&vs->xs, el, count, strides) < 0) {
		static bool said;
		if (!said) {
			said = true;
			xsdk_log_write("d3d8: layout refused: shader reads registers %04X; declaration (%u tokens):", (unsigned)vs->info.inputs, (unsigned)vs->decl_count);
			for (u32 i = 0; i < vs->decl_count; i++) xsdk_log_write("  %08X", (unsigned)vs->decl[i]);
			for (u32 i = 0; i < count; i++) xsdk_log_write("  element usage %u index %u format %u stream %u offset %u", (unsigned)el[i].usage, (unsigned)el[i].usage_index, (unsigned)el[i].format, (unsigned)el[i].stream, (unsigned)el[i].offset_bytes);
		}
		return -3;
	}
	if (xsdk_shader_link(&vs->xs, &ps->xs) < 0) return -4;
	return 0;
}
static u32 dev_CreateVertexShader(void)
{
	const u32 func = ARG(2), out = ARG(3);
	if (!out) return D3DERR_INVALIDCALL;
	u32 h = 0;
	pending_declared = 0; memset(pending_ncomp, 0, sizeof pending_ncomp);
	if (func && ARG(1)) {
		for (u32 n = 0; n < 63 && G(ARG(1) + 4 * n) != 0xFFFFFFFFu; n++) { const u32 t = G(ARG(1) + 4 * n); if (t >> 29 == 2) { pending_declared |= 1u << (t & 15); const u32 ty = (t >> 16) & 15; pending_ncomp[t & 15] = ty < 4 ? (uint8_t)(ty + 1) : 4; } }
	}
	if (func) h = shader_new(vshaders, func, 0x0000FFFFu);
	pending_declared = 0;
	if (func && !h) return E_FAIL;
	if (h) {                                            // the declaration: stream and register tokens up to 0xFFFFFFFF
		const u32 decl = ARG(1);
		u32 n = 0;
		while (decl && n < 63 && G(decl + 4 * n) != 0xFFFFFFFFu) { vshaders[h].decl[n] = G(decl + 4 * n); n++; }
		vshaders[h].decl_count = n;
	}
	P(out, func ? (h | 0x80000000u) : 0);
	return S_OK;
}
static u32 dev_DeleteVertexShader(void)
{
	const u32 h = ARG(1) & 0x7FFFFFFFu;
	if (h < MAX_SHADERS) { free(vshaders[h].tokens); if (vshaders[h].loaded) xsdk_shader_free(&vshaders[h].xs); free(vshaders[h].container); memset(&vshaders[h], 0, sizeof vshaders[h]); }
	return S_OK;
}
static u32 dev_CreatePixelShader(void)
{
	const u32 func = ARG(1), out = ARG(2);
	if (!func || !out) return D3DERR_INVALIDCALL;
	const u32 h = shader_new(pshaders, func, 0x0000FFFFu);
	if (!h) return E_FAIL;
	P(out, h);
	return S_OK;
}
static u32 dev_DeletePixelShader(void)
{
	const u32 h = ARG(1);
	if (h < MAX_SHADERS) { for (int a = 0; a < 8; a++) if (pshaders[h].alpha[a]) { shader_t *v = pshaders[h].alpha[a]; if (v->loaded) xsdk_shader_free(&v->xs); free(v->container); free(v); }
	  free(pshaders[h].tokens); if (pshaders[h].loaded) xsdk_shader_free(&pshaders[h].xs); free(pshaders[h].container); memset(&pshaders[h], 0, sizeof pshaders[h]); }
	return S_OK;
}

// ---- resources --------------------------------------------------------------------------------------------------------
static u32 dev_CreateVertexBuffer(void)
{
	const u32 len = ARG(1), out = ARG(5);
	if (!out || !len) return D3DERR_INVALIDCALL;
	const u32 g = obj_new(I_VB);
	if (!g) return E_FAIL;
	obj_t *o = obj_of(g);
	o->data = gwg_alloc(len); o->size = len; o->usage = ARG(2); o->fvf = ARG(3); o->pool = ARG(4);
	if (!o->data) { obj_release(g); return E_FAIL; }
	memset(gwg_guest() + o->data, 0, len);
	P(out, g);
	return S_OK;
}
static u32 dev_CreateIndexBuffer(void)
{
	const u32 len = ARG(1), out = ARG(5);
	if (!out || !len) return D3DERR_INVALIDCALL;
	const u32 g = obj_new(I_IB);
	if (!g) return E_FAIL;
	obj_t *o = obj_of(g);
	o->data = gwg_alloc(len); o->size = len; o->usage = ARG(2); o->format = ARG(3); o->pool = ARG(4);
	if (!o->data) { obj_release(g); return E_FAIL; }
	memset(gwg_guest() + o->data, 0, len);
	P(out, g);
	return S_OK;
}
static u32 buf_Lock(void)
{
	obj_t *o = obj_of(ARG(0));
	const u32 off = ARG(1), out = ARG(3);
	if (!out || off > o->size) return D3DERR_INVALIDCALL;
	P(out, o->data + off);
	return S_OK;
}
static u32 buf_Unlock(void) { return S_OK; }
static u32 buf_GetDesc(void)
{
	obj_t *o = obj_of(ARG(0));
	const u32 d = ARG(1);                                   // D3DVERTEXBUFFER_DESC / D3DINDEXBUFFER_DESC: format, type, usage, pool, size, fvf
	P(d, o->kind == I_VB ? 0 : o->format); P(d + 4, o->kind == I_VB ? 10 : 11); P(d + 8, o->usage); P(d + 12, o->pool); P(d + 16, o->size); P(d + 20, o->fvf);
	return S_OK;
}

static u32 dev_CreateTexture(void)
{
	const u32 w = ARG(1), h = ARG(2), usage = ARG(4), fmt = ARG(5), pool = ARG(6), out = ARG(7);
	u32 levels = ARG(3);
	if (!out || !w || !h) return D3DERR_INVALIDCALL;
	if (!levels) { levels = 1; for (u32 s = w > h ? w : h; s > 1; s >>= 1) levels++; }
	if (levels > MAX_LEVELS) levels = MAX_LEVELS;
	const u32 g = obj_new(I_TEX);
	if (!g) return E_FAIL;
	obj_t *o = obj_of(g);
	o->w = w; o->h = h; o->levels = 0; o->format = fmt; o->usage = usage; o->pool = pool;
	for (u32 l = 0; l < levels; l++) {
		const u32 lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
		o->level_data[l] = gwg_alloc(level_bytes(fmt, lw, lh));
		if (!o->level_data[l]) { obj_release(g); return E_FAIL; }
		o->levels = l + 1;
		memset(gwg_guest() + o->level_data[l], 0, level_bytes(fmt, lw, lh));
	}
	P(out, g);
	return S_OK;
}
static void level_size(const obj_t *o, u32 l, u32 *w, u32 *h) { *w = o->w >> l ? o->w >> l : 1; *h = o->h >> l ? o->h >> l : 1; }
static u32 tex_GetLevelCount(void) { return obj_of(ARG(0))->levels; }
static void fill_surface_desc(u32 d, u32 fmt, u32 type, u32 usage, u32 pool, u32 size, u32 w, u32 h)
{
	P(d, fmt); P(d + 4, type); P(d + 8, usage); P(d + 12, pool); P(d + 16, size); P(d + 20, 0); P(d + 24, w); P(d + 28, h);
}
static u32 tex_GetLevelDesc(void)
{
	obj_t *o = obj_of(ARG(0));
	const u32 l = ARG(1), d = ARG(2);
	if (l >= o->levels || !d) return D3DERR_INVALIDCALL;
	u32 w, h; level_size(o, l, &w, &h);
	fill_surface_desc(d, o->format, 1, o->usage, o->pool, level_bytes(o->format, w, h), w, h);
	return S_OK;
}
static u32 tex_LockRect(void)
{
	obj_t *o = obj_of(ARG(0));
	const u32 l = ARG(1), out = ARG(2), rect = ARG(3);
	if (l >= o->levels || !out) return D3DERR_INVALIDCALL;
	o->dirty = true;
	u32 w, h; level_size(o, l, &w, &h);
	const u32 pitch = level_pitch(o->format, w);
	u32 bits = o->level_data[l];
	if (rect) bits += G(rect + 4) * pitch + G(rect) * fmt_bits(o->format) / 8;      // RECT: left, top, right, bottom
	P(out, pitch); P(out + 4, bits);
	return S_OK;
}
static u32 tex_UnlockRect(void) { return S_OK; }
static u32 tex_GetSurfaceLevel(void)
{
	obj_t *t = obj_of(ARG(0));
	const u32 l = ARG(1), out = ARG(2);
	if (l >= t->levels || !out) return D3DERR_INVALIDCALL;
	const u32 g = obj_new(I_SURF);
	if (!g) return E_FAIL;
	obj_t *s = obj_of(g);
	level_size(t, l, &s->w, &s->h);
	s->format = t->format; s->usage = t->usage; s->pool = t->pool; s->data = t->level_data[l];
	s->parent = ARG(0); s->level = l;
	obj_addref(ARG(0));
	P(out, g);
	return S_OK;
}
static u32 surf_GetDesc(void)
{
	obj_t *s = obj_of(ARG(0));
	const u32 d = ARG(1);
	if (!d) return D3DERR_INVALIDCALL;
	fill_surface_desc(d, s->format, 1, s->usage, s->pool, level_bytes(s->format, s->w, s->h), s->w, s->h);
	return S_OK;
}
static u32 surf_LockRect(void)
{
	obj_t *s = obj_of(ARG(0));
	const u32 out = ARG(1), rect = ARG(2);
	if (!out) return D3DERR_INVALIDCALL;
	if (s->parent) obj_of(s->parent)->dirty = true;
	if (!s->data) {                                         // a back buffer or depth surface: storage on first lock
		s->data = gwg_alloc(level_bytes(s->format, s->w, s->h));
		if (!s->data) return E_FAIL;
	}
	const u32 pitch = level_pitch(s->format, s->w);
	u32 bits = s->data;
	if (rect) bits += G(rect + 4) * pitch + G(rect) * fmt_bits(s->format) / 8;
	P(out, pitch); P(out + 4, bits);
	return S_OK;
}
static u32 surf_UnlockRect(void) { return S_OK; }

// CopyRects(source, source rects, count, destination, destination points): the game fills system-memory surfaces and copies
// them into the textures; both live in guest memory, so this is a row copy (whole level when the formats are block-compressed)
static u32 dev_CopyRects(void)
{
	obj_t *src = obj_of(ARG(1)), *dst = obj_of(ARG(4));
	const u32 rects = ARG(2), n = ARG(3), points = ARG(5);
	if (!src || !dst || src->format != dst->format) return D3DERR_INVALIDCALL;
	if (!src->data) src->data = gwg_alloc(level_bytes(src->format, src->w, src->h));
	if (!dst->data) dst->data = gwg_alloc(level_bytes(dst->format, dst->w, dst->h));
	if (!src->data || !dst->data) return E_FAIL;
	uint8_t *gm = gwg_guest();
	if (dst->parent) obj_of(dst->parent)->dirty = true;
	if (src->format == F_DXT1 || src->format == F_DXT3 || src->format == F_DXT5) {
		const u32 sb = level_bytes(src->format, src->w, src->h), db = level_bytes(dst->format, dst->w, dst->h);
		memcpy(gm + dst->data, gm + src->data, sb < db ? sb : db);
		return S_OK;
	}
	const u32 bpp = fmt_bits(src->format) / 8, sp = level_pitch(src->format, src->w), dp = level_pitch(dst->format, dst->w);
	for (u32 i = 0; i < (rects && n ? n : 1); i++) {
		u32 l = 0, t = 0, r = src->w, b = src->h;
		if (rects && n) { l = G(rects + 16 * i); t = G(rects + 16 * i + 4); r = G(rects + 16 * i + 8); b = G(rects + 16 * i + 12); }
		const u32 x = points && n ? G(points + 8 * i) : l, y = points && n ? G(points + 8 * i + 4) : t;
		if (r > src->w) r = src->w;
		if (b > src->h) b = src->h;
		if (l >= r || t >= b || x >= dst->w || y >= dst->h) continue;
		u32 bytes = (r - l) * bpp;
		if (x + (r - l) > dst->w) bytes = (dst->w - x) * bpp;
		for (u32 row = 0; row < b - t && y + row < dst->h; row++)
			memcpy(gm + dst->data + (y + row) * dp + x * bpp, gm + src->data + (t + row) * sp + l * bpp, bytes);
	}
	return S_OK;
}

// ---- drawing ------------------------------------------------------------------------------------------------------
// Vertices and indices are copied into a pool the GPU reads, each guest word stored as the number it holds (the console
// is big-endian, so a word-for-word copy through G() is the byte swap). The pool is reused once the frame's work is done.
void gwg_d3d8_gpu_ready(u32 w, u32 h) { gpu.ready = true; gpu.w = w; gpu.h = h; }

static void note_draw(u32 type, u32 prims)
{
	dev.draws++; dev.prims += prims;
	if (type < 8) dev.draws_by_type[type]++;
}
static u32 prim_vertices(u32 type, u32 n)
{
	switch (type) { case 1: return n; case 2: return 2 * n; case 3: return n + 1; case 4: return 3 * n; case 5: case 6: return n + 2; default: return 0; }
}
static u32 xs_type(u32 d3d) { return d3d == 5 ? XSDK_PRIMITIVE_TRIANGLE_STRIP : d3d == 6 ? XSDK_PRIMITIVE_TRIANGLE_FAN : d3d; }
static uint32_t pool_take(u32 bytes, volatile uint32_t **out)
{
	bytes = (bytes + 31) & ~31u;
	if (gpu.used + bytes > POOL_BYTES) return 0;
	*out = gpu.mem + gpu.used / 4;
	const uint32_t addr = xsdk_gpu_address(*out);
	gpu.used += bytes;
	return addr;
}

// ---- textures: the guest's little-endian levels, converted for the GPU on first use and after a Lock ---------------------
static bool xs_format(u32 f, u32 *xf, const u32 **swz, u32 *unit)
{
	static const u32 rgb1[4] = { XSDK_CHANNEL_RED, XSDK_CHANNEL_GREEN, XSDK_CHANNEL_BLUE, XSDK_CHANNEL_ONE };
	static const u32 a_only[4] = { XSDK_CHANNEL_ZERO, XSDK_CHANNEL_ZERO, XSDK_CHANNEL_ZERO, XSDK_CHANNEL_RED };
	static const u32 lum[4] = { XSDK_CHANNEL_RED, XSDK_CHANNEL_RED, XSDK_CHANNEL_RED, XSDK_CHANNEL_ONE };
	static const u32 lum_a[4] = { XSDK_CHANNEL_RED, XSDK_CHANNEL_RED, XSDK_CHANNEL_RED, XSDK_CHANNEL_GREEN };
	*swz = NULL; *unit = 2;
	switch (f) {
	case F_A8R8G8B8: *xf = XSDK_FORMAT_A8R8G8B8; *unit = 4; return true;
	case F_X8R8G8B8: *xf = XSDK_FORMAT_A8R8G8B8; *unit = 4; *swz = rgb1; return true;
	case F_R5G6B5: *xf = XSDK_FORMAT_R5G6B5; return true;
	case F_A1R5G5B5: *xf = XSDK_FORMAT_A1R5G5B5; return true;
	case F_X1R5G5B5: *xf = XSDK_FORMAT_A1R5G5B5; *swz = rgb1; return true;
	case F_A4R4G4B4: *xf = XSDK_FORMAT_A4R4G4B4; return true;
	case F_A8: *xf = XSDK_FORMAT_R8; *unit = 1; *swz = a_only; return true;
	case F_L8: *xf = XSDK_FORMAT_R8; *unit = 1; *swz = lum; return true;
	case F_A8L8: *xf = XSDK_FORMAT_R8G8; *unit = 1; *swz = lum_a; return true;
	case F_DXT1: *xf = XSDK_FORMAT_DXT1; return true;
	case F_DXT3: *xf = XSDK_FORMAT_DXT3; return true;
	case F_DXT5: *xf = XSDK_FORMAT_DXT5; return true;
	default: return false;
	}
}
// Makes sure the texture has a console copy that matches the guest's levels.
static bool tex_ready(obj_t *o)
{
	if (o->xt_ready && !o->dirty) return true;
	u32 xf, unit; const u32 *swz;
	if (!xs_format(o->format, &xf, &swz, &unit)) return false;
	if (!o->xt_ready) {
		const bool pow2 = !(o->w & (o->w - 1)) && !(o->h & (o->h - 1));
		if (xsdk_texture_create(&o->xt, xf, o->w, o->h, pow2 ? o->levels : 1, pow2) < 0) return false;
		if (swz) xsdk_texture_swizzle(&o->xt, swz);
		o->xt_ready = true;
		gpu_tex_bytes += o->xt.size_bytes; gpu_tex_count++; if (gpu_tex_bytes > gpu_tex_peak) gpu_tex_peak = gpu_tex_bytes;
	} else {
		xsdk_gpu_wait(xsdk_gpu_fence(), 1000);                 // an earlier draw may still be reading it
	}
	const u32 levels = o->xt.levels < o->levels ? o->xt.levels : o->levels;
	for (u32 l = 0; l < levels; l++) {
		u32 w, h; level_size(o, l, &w, &h);
		const u32 bytes = level_bytes(o->format, w, h), pitch = level_pitch(o->format, w);
		uint8_t *tmp = malloc(bytes);
		if (!tmp) return false;
		const uint8_t *src = gwg_guest() + o->level_data[l];
		if (unit == 4) for (u32 i = 0; i + 4 <= bytes; i += 4) { const u32 v = src[i] | src[i + 1] << 8 | src[i + 2] << 16 | (u32)src[i + 3] << 24; memcpy(tmp + i, &v, 4); }
		else if (unit == 2) for (u32 i = 0; i + 2 <= bytes; i += 2) { const uint16_t v = (uint16_t)(src[i] | src[i + 1] << 8); memcpy(tmp + i, &v, 2); }
		else memcpy(tmp, src, bytes);
		xsdk_texture_upload(&o->xt, l, tmp, pitch);
		free(tmp);
	}
	o->dirty = false;
	return true;
}
static u32 xs_address(u32 a)
{
	switch (a) { case 2: return XSDK_ADDRESS_MIRROR; case 3: return XSDK_ADDRESS_CLAMP; case 4: return XSDK_ADDRESS_BORDER; case 5: return XSDK_ADDRESS_MIRROR_ONCE; default: return XSDK_ADDRESS_WRAP; }
}
static u32 xs_filter(u32 f) { return f == 1 ? XSDK_FILTER_POINT : XSDK_FILTER_LINEAR; }
// Binds the textures the pixel shader samples. False when one is missing.
static bool bind_textures(const shader_t *ps)
{
	for (u32 n = 0; n < 4; n++) {
		if (!(ps->info.samplers >> n & 1)) continue;
		if (!dev.tex[n]) return false;
		obj_t *o = obj_of(dev.tex[n]);
		if (o->kind != I_TEX || !tex_ready(o)) return false;
		XsdkSampler sm;
		memset(&sm, 0, sizeof sm);
		const u32 *t = dev.tss[n];
		sm.address_u = sm.address_w = xs_address(t[13] ? t[13] : 1);
		sm.address_v = xs_address(t[14] ? t[14] : 1);
		sm.mag_filter = xs_filter(t[16] ? t[16] : 1);
		sm.min_filter = xs_filter(t[17] ? t[17] : 1);
		sm.mip_filter = t[18] == 2 ? XSDK_FILTER_LINEAR : XSDK_FILTER_POINT;
		sm.level_count = o->xt.levels;
		sm.max_anisotropy = 1;
		XsdkSamplerState st;
		xsdk_texture_sampler_state(&st, &sm);
		xsdk_gpu_set_texture(ps->sampler_slot[n], &o->xt, &st);
	}
	return true;
}
// The vertex shader with its output position turned a quarter turn (gwg_cfg.rotation 1 or 2), compiled on first need.
static shader_t *vs_rot_variant(shader_t *base, u32 mode)
{
	if (mode < 1 || mode > 2) return base;
	if (base->alpha[mode]) return base->alpha[mode]->loaded ? base->alpha[mode] : base;
	shader_t *v = calloc(1, sizeof *v);
	if (!v) return base;
	v->tokens = base->tokens; v->count = base->count;
	memcpy(v->decl, base->decl, sizeof v->decl); v->decl_count = base->decl_count;
	const u32 keep_declared = pending_declared; uint8_t keep_ncomp[16]; memcpy(keep_ncomp, pending_ncomp, 16);
	pending_declared = base->info.declared; memcpy(pending_ncomp, base->info.ncomp, 16);
	shader_compile(v, 0, (int)mode);
	pending_declared = keep_declared; memcpy(pending_ncomp, keep_ncomp, 16);
	v->tokens = NULL;
	base->alpha[mode] = v;
	return v->loaded ? v : base;
}
// The pixel shader with an alpha test for D3DCMP function `func` (kill when it fails), compiled on first need.
static shader_t *ps_alpha_variant(shader_t *base, u32 func)
{
	if (func < 1 || func > 7) return base;
	if (base->alpha[func]) return base->alpha[func]->loaded ? base->alpha[func] : base;
	shader_t *v = calloc(1, sizeof *v);
	if (!v) return base;
	v->tokens = base->tokens; v->count = base->count; v->alpha_func = func;
	shader_compile(v, 1, (int)func);
	v->tokens = NULL;
	base->alpha[func] = v;
	return v->loaded ? v : base;
}
static u32 xs_blend(u32 b)
{
	switch (b) {
	case 1: return XSDK_BLEND_ZERO;               case 2: return XSDK_BLEND_ONE;
	case 3: return XSDK_BLEND_SRC_COLOR;          case 4: return XSDK_BLEND_ONE_MINUS_SRC_COLOR;
	case 5: return XSDK_BLEND_SRC_ALPHA;          case 6: return XSDK_BLEND_ONE_MINUS_SRC_ALPHA;
	case 7: return XSDK_BLEND_DST_ALPHA;          case 8: return XSDK_BLEND_ONE_MINUS_DST_ALPHA;
	case 9: return XSDK_BLEND_DST_COLOR;          case 10: return XSDK_BLEND_ONE_MINUS_DST_COLOR;
	case 11: return XSDK_BLEND_SRC_ALPHA_SATURATE;
	default: return XSDK_BLEND_ONE;
	}
}
static u32 xs_compare(u32 c)                      // D3DCMP_NEVER (1) .. ALWAYS (8)
{
	static const u32 m[9] = { XSDK_COMPARE_ALWAYS, XSDK_COMPARE_NEVER, XSDK_COMPARE_LESS, XSDK_COMPARE_EQUAL, XSDK_COMPARE_LESS_EQUAL,
		XSDK_COMPARE_GREATER, XSDK_COMPARE_NOT_EQUAL, XSDK_COMPARE_GREATER_EQUAL, XSDK_COMPARE_ALWAYS };
	return m[c > 8 ? 0 : c];
}
// The render states a draw needs, from what the game set: culling, depth, blending and the viewport.
static void apply_states(void)
{
	XsdkRaster r = { .cull = XSDK_CULL_NONE, .front_clockwise = true, .fill = dev.rs[8] == 2 ? XSDK_FILL_WIREFRAME : dev.rs[8] == 1 ? XSDK_FILL_POINTS : XSDK_FILL_SOLID };
	if (dev.rs[22] == 2) r.cull = XSDK_CULL_FRONT;                  // D3DCULL_CW culls clockwise (front) faces
	else if (dev.rs[22] == 3) r.cull = XSDK_CULL_BACK;
	XsdkRasterState rst;
	xsdk_gpu_raster_state(&rst, &r);
	xsdk_gpu_set_raster(&rst);

	XsdkDepthStencil d = { .depth_test = dev.rs[7] != 0, .depth_write = dev.rs[14] != 0, .depth_compare = xs_compare(dev.rs[23]) };
	XsdkDepthStencilState dst;
	xsdk_gpu_depth_stencil_state(&dst, &d);
	xsdk_gpu_set_depth_stencil(&dst);

	XsdkBlend b = { .color_source = XSDK_BLEND_ONE, .color_dest = XSDK_BLEND_ZERO, .color_op = XSDK_BLEND_OP_ADD,
		.alpha_source = XSDK_BLEND_ONE, .alpha_dest = XSDK_BLEND_ZERO, .alpha_op = XSDK_BLEND_OP_ADD, .write_mask = dev.rs[168] & 0xF };
	if (dev.rs[27]) {
		static const u32 ops[6] = { XSDK_BLEND_OP_ADD, XSDK_BLEND_OP_ADD, XSDK_BLEND_OP_SUBTRACT, XSDK_BLEND_OP_REVERSE_SUBTRACT, XSDK_BLEND_OP_MIN, XSDK_BLEND_OP_MAX };
		b.color_source = b.alpha_source = xs_blend(dev.rs[19]);
		b.color_dest = b.alpha_dest = xs_blend(dev.rs[20]);
		b.color_op = b.alpha_op = ops[dev.rs[171] > 5 ? 1 : dev.rs[171]];
	}
	XsdkBlendState bst;
	xsdk_gpu_blend_state(&bst, &b);
	xsdk_gpu_set_blend(&bst);

	// The game's viewport, scaled to fit the display and centred (the game is 4:3, the display 16:9).
	// A render-target texture is drawn at its own size; the back buffer is scaled to the display.
	const obj_t *rts = gpu.cur_tex ? obj_of(dev.rt) : NULL;
	const float dw = rts ? (float)rts->w : (float)dev.w, dh = rts ? (float)rts->h : (float)dev.h;
	const float tw = rts ? dw : (float)gpu.w, th = rts ? dh : (float)gpu.h;
	const u32 rot = rts ? 0 : gwg_cfg.rotation;               // the back buffer is turned a quarter turn: its frame is then dh wide and dw high
	const float fw = rot ? dh : dw, fh = rot ? dw : dh;
	float sc = tw / fw;
	if (th / fh < sc) sc = th / fh;
	const float ox = (tw - fw * sc) / 2.0f, oy = (th - fh * sc) / 2.0f;
	float minz, maxz;
	memcpy(&minz, &dev.viewport[4], 4); memcpy(&maxz, &dev.viewport[5], 4);
	float gx = (float)dev.viewport[0], gy = (float)dev.viewport[1], gw = (float)dev.viewport[2], gh = (float)dev.viewport[3];
	if (rot == 2) { const float nx = dh - gy - gh, ny = gx, nw = gh, nh = gw; gx = nx; gy = ny; gw = nw; gh = nh; }
	else if (rot == 1) { const float nx = gy, ny = dw - gx - gw, nw = gh, nh = gw; gx = nx; gy = ny; gw = nw; gh = nh; }
	const float vx = ox + gx * sc, vy = oy + gy * sc;
	const float vw = gw * sc, vh = gh * sc;
	xsdk_gpu_set_viewport(vx, vy, vw, vh, minz, maxz);
	xsdk_gpu_set_scissor((uint32_t)vx, (uint32_t)vy, (uint32_t)vw, (uint32_t)vh);
}
// ---- render-target textures: the game draws into a texture (its shadow map), which eDRAM resolves into when it goes back to the back buffer
static void rt_clear_floats(u32 argb, float c[4])
{
	c[0] = (float)(argb >> 16 & 255) / 255.0f; c[1] = (float)(argb >> 8 & 255) / 255.0f; c[2] = (float)(argb & 255) / 255.0f; c[3] = (float)(argb >> 24) / 255.0f;
}
static void rt_set_target(const obj_t *o)
{
	// the texture's tiles sit after the back buffer's colour and depth, so the frame drawn so far stays in eDRAM
	const u32 main_tiles = 2 * xsdk_gpu_target_tiles(gpu.w, gpu.h);
	const XsdkColorTarget ct = { XSDK_TARGET_8_8_8_8, main_tiles };
	xsdk_gpu_set_targets(o->w, o->h, &ct, 1, main_tiles + xsdk_gpu_color_target_tiles(o->w, o->h, XSDK_TARGET_8_8_8_8));
}
static bool rt_begin(u32 tex)
{
	obj_t *o = obj_of(tex);
	if ((o->format != F_A8R8G8B8 && o->format != F_X8R8G8B8) || !tex_ready(o)) {
		static bool said;
		if (!said) { said = true; xsdk_log_write("d3d8: a render-target texture of format %u is not supported", (unsigned)o->format); }
		return false;
	}
	rt_set_target(o);
	if (gpu.rt_clear) {            // Clear(TARGET): a resolve clears eDRAM, and the texture it copies into is drawn over next
		float c[4]; rt_clear_floats(gpu.rt_clear_argb, c);
		xsdk_gpu_resolve_target(0, &o->xt, c);
		rt_set_target(o);
		gpu.rt_clear = false;
	}
	gpu.cur_tex = tex; gpu.target_set = true;
	return true;
}
// Copies the open render-target texture's eDRAM target into its texture; eDRAM is left cleared to the back buffer's colour.
static void rt_finish(void)
{
	obj_t *o = obj_of(gpu.cur_tex);
	float c[4]; rt_clear_floats(dev.edram_clear, c);
	xsdk_gpu_resolve_target(0, &o->xt, c);
	o->dirty = false;
	gpu.target_set = false; gpu.cur_tex = 0;
}
static bool draw_begin(shader_t **vs, shader_t **ps)
{
	if (!gpu.ready || !(dev.vs & 0x80000000u) || !dev.ps) return false;
	if ((dev.vs & 0x7FFFFFFFu) >= MAX_SHADERS || dev.ps >= MAX_SHADERS) return false;
	*vs = &vshaders[dev.vs & 0x7FFFFFFFu]; *ps = &pshaders[dev.ps];
	if (gwg_cfg.rotation && !rt_texture_of(dev.rt) && (*vs)->loaded) *vs = vs_rot_variant(*vs, gwg_cfg.rotation);
	if (dev.rs[15] && dev.rs[25] != 8) *ps = ps_alpha_variant(*ps, dev.rs[25]);
	if (!(*vs)->loaded || !(*ps)->loaded) return false;
	if (!gpu.mem) { gpu.mem = xsdk_gpu_alloc(POOL_BYTES); if (!gpu.mem) return false; }
	const u32 want = rt_texture_of(dev.rt);
	if (gpu.target_set && gpu.cur_tex != want) {
		if (gpu.cur_tex) rt_finish();
		else gpu.target_set = false;   // the back buffer's frame so far stays in eDRAM, outside the texture's tiles
	}
	if (!gpu.target_set) {
		if (!gpu.frame_open) {
			xsdk_gpu_wait(xsdk_gpu_fence(), 1000);             // the last frame's draws are done with the pool
			gpu.used = 0;
			gpu.frame_open = true;
		}
		if (want) { if (!rt_begin(want)) return false; }
		else { xsdk_gpu_set_target(gpu.w, gpu.h); gpu.target_set = true; gpu.cur_tex = 0; }
	}
	if ((*vs)->bound_ps != *ps || (*vs)->bound_stride != dev.stream_stride[0]) {
		const int br = shader_bind(*vs, *ps, dev.stream_stride);
		if (br < 0) { xsdk_log_write("d3d8: shader_bind failed (%d) vs %08x ps %u", br, (unsigned)dev.vs, (unsigned)dev.ps); return false; }
		(*vs)->bound_ps = *ps; (*vs)->bound_stride = dev.stream_stride[0];
	}
	apply_states();
	if (!bind_textures(*ps)) { static int once; if (!once++) xsdk_log_write("d3d8: draw skipped, a texture the pixel shader samples is missing or unsupported"); return false; }
	xsdk_gpu_set_shaders(&(*vs)->xs, &(*ps)->xs);
	float f[96 * 4];
	for (u32 i = 0; i < 96 * 4; i++) { u32 w; memcpy(&w, (const float *)dev.vsc + i, 4); w = __builtin_bswap32(w); memcpy(&f[i], &w, 4); }
	// dev.vsc holds the guest's little-endian bytes, which the line above turned into host floats
	if ((*vs)->block_regs) xsdk_gpu_set_vertex_constants((*vs)->block_reg, f, (*vs)->block_regs > 96 ? 96 : (*vs)->block_regs);
	for (u32 i = 0; i < (*vs)->nlits; i++) xsdk_gpu_set_vertex_constants((*vs)->lits[i].reg, (*vs)->lits[i].v, 1);
	for (u32 i = 0; i < 8 * 4; i++) { u32 w; memcpy(&w, (const float *)dev.psc + i, 4); w = __builtin_bswap32(w); memcpy(&f[i], &w, 4); }
	if ((*ps)->block_regs) xsdk_gpu_set_pixel_constants((*ps)->block_reg, f, (*ps)->block_regs > 8 ? 8 : (*ps)->block_regs);
	for (u32 i = 0; i < (*ps)->nlits; i++) xsdk_gpu_set_pixel_constants((*ps)->lits[i].reg, (*ps)->lits[i].v, 1);
	if ((*ps)->alpha_func) { const float ref[4] = { (float)(dev.rs[24] & 0xFF) / 255.0f, 0, 0, 0 }; xsdk_gpu_set_pixel_constants((*ps)->block_reg + 8, ref, 1); }
	return true;
}
// Copies count vertices of stride bytes from guest memory src into the pool and points stream 0 at them.
static bool upload_vertices(u32 src, u32 stride, u32 count)
{
	volatile uint32_t *p;
	const u32 bytes = stride * count;
	const uint32_t addr = pool_take(bytes, &p);
	if (!addr) return false;
	for (u32 i = 0; i < (bytes + 3) / 4; i++) p[i] = G(src + 4 * i);
	xsdk_gpu_invalidate(addr, bytes);
	xsdk_gpu_set_vertices(0, addr, bytes);
	return true;
}
static u32 vb_address(u32 stream)
{
	if (stream >= 16 || !dev.stream_vb[stream]) return 0;
	return obj_of(dev.stream_vb[stream])->data;
}
static void draw_plain(u32 type, u32 first, u32 prims)
{
	shader_t *vs, *ps;
	const u32 stride = dev.stream_stride[0], base = vb_address(0), n = prim_vertices(type, prims);
	if (!stride || !base || !n || !draw_begin(&vs, &ps)) return;
	if (!upload_vertices(base + first * stride, stride, n)) return;
	xsdk_gpu_draw(xs_type(type), n);
}
// Indexed: min..min+num vertices, 16-bit indices rebased to the first of them.
static void draw_indexed(u32 type, u32 min, u32 num, u32 index_src, u32 prims, u32 vertex_src, u32 stride, u32 base_vertex)
{
	shader_t *vs, *ps;
	const u32 n = prim_vertices(type, prims);
	if (!stride || !vertex_src || !n || !draw_begin(&vs, &ps)) return;
	if (!upload_vertices(vertex_src + (base_vertex + min) * stride, stride, num)) return;
	volatile uint32_t *p;
	const uint32_t addr = pool_take(n * 2, &p);
	if (!addr) return;
	volatile uint16_t *h = (volatile uint16_t *)p;
	for (u32 i = 0; i < n; i++) h[i] = (uint16_t)(gwg_guest()[index_src + 2 * i] | gwg_guest()[index_src + 2 * i + 1] << 8) - (uint16_t)min;
	xsdk_gpu_invalidate(addr, n * 2);
	xsdk_gpu_draw_indexed(xs_type(type), addr, n, false);
}
static u32 dev_DrawPrimitive(void) { note_draw(ARG(1), ARG(3)); draw_plain(ARG(1), ARG(2), ARG(3)); return S_OK; }
static u32 dev_DrawIndexedPrimitive(void)
{
	note_draw(ARG(1), ARG(5));
	if (dev.ib) draw_indexed(ARG(1), ARG(2), ARG(3), obj_of(dev.ib)->data + 2 * ARG(4), ARG(5), vb_address(0), dev.stream_stride[0], dev.base_vertex);
	return S_OK;
}
static u32 dev_DrawPrimitiveUP(void)
{
	note_draw(ARG(1), ARG(2));
	shader_t *vs, *ps;
	const u32 stride = ARG(4), n = prim_vertices(ARG(1), ARG(2));
	if (!stride || !n) return S_OK;
	const u32 saved = dev.stream_stride[0]; dev.stream_stride[0] = stride;
	if (draw_begin(&vs, &ps) && upload_vertices(ARG(3), stride, n)) xsdk_gpu_draw(xs_type(ARG(1)), n);
	dev.stream_stride[0] = saved;
	return S_OK;
}
static u32 dev_DrawIndexedPrimitiveUP(void)
{
	note_draw(ARG(1), ARG(4));
	if (ARG(6) != 101) return S_OK;                                       // 16-bit indices only
	const u32 saved = dev.stream_stride[0]; dev.stream_stride[0] = ARG(8);
	draw_indexed(ARG(1), ARG(2), ARG(3), ARG(5), ARG(4), ARG(7), ARG(8), 0);
	dev.stream_stride[0] = saved;
	return S_OK;
}

// ---- binding ------------------------------------------------------------------------------------------------------
typedef struct { int iface; const char *name; u32 (*fn)(void); } impl_t;
static const impl_t impls[] = {
	{ -1, "QueryInterface", m_QueryInterface }, { -1, "AddRef", m_AddRef }, { -1, "Release", m_Release },
	{ I_D3D8, "GetAdapterCount", d3d_GetAdapterCount }, { I_D3D8, "GetAdapterIdentifier", d3d_GetAdapterIdentifier },
	{ I_D3D8, "GetAdapterModeCount", d3d_GetAdapterModeCount }, { I_D3D8, "EnumAdapterModes", d3d_EnumAdapterModes },
	{ I_D3D8, "GetAdapterDisplayMode", d3d_GetAdapterDisplayMode }, { I_D3D8, "CheckDeviceFormat", d3d_CheckDeviceFormat },
	{ I_D3D8, "CheckDeviceMultiSampleType", d3d_CheckDeviceMultiSampleType }, { I_D3D8, "GetDeviceCaps", d3d_GetDeviceCaps },
	{ I_D3D8, "GetAdapterMonitor", d3d_GetAdapterMonitor }, { I_D3D8, "CreateDevice", d3d_CreateDevice },
	{ I_DEV, "TestCooperativeLevel", dev_TestCooperativeLevel }, { I_DEV, "GetAvailableTextureMem", dev_GetAvailableTextureMem },
	{ I_DEV, "GetDeviceCaps", dev_GetDeviceCaps }, { I_DEV, "GetDisplayMode", dev_GetDisplayMode }, { I_DEV, "Reset", dev_Reset },
	{ I_DEV, "Present", dev_Present }, { I_DEV, "BeginScene", dev_BeginScene }, { I_DEV, "EndScene", dev_EndScene }, { I_DEV, "Clear", dev_Clear },
	{ I_DEV, "CreateDepthStencilSurface", dev_CreateDepthStencilSurface }, { I_DEV, "CreateRenderTarget", dev_CreateRenderTarget }, { I_DEV, "CreateImageSurface", dev_CreateImageSurface },
	{ I_DEV, "GetBackBuffer", dev_GetBackBuffer }, { I_DEV, "GetDepthStencilSurface", dev_GetDepthStencilSurface },
	{ I_DEV, "GetRenderTarget", dev_GetRenderTarget }, { I_DEV, "SetRenderTarget", dev_SetRenderTarget },
	{ I_DEV, "SetRenderState", dev_SetRenderState }, { I_DEV, "GetRenderState", dev_GetRenderState },
	{ I_DEV, "SetTextureStageState", dev_SetTextureStageState }, { I_DEV, "GetTextureStageState", dev_GetTextureStageState },
	{ I_DEV, "SetTexture", dev_SetTexture }, { I_DEV, "GetTexture", dev_GetTexture }, { I_DEV, "SetViewport", dev_SetViewport },
	{ I_DEV, "GetViewport", dev_GetViewport }, { I_DEV, "SetStreamSource", dev_SetStreamSource }, { I_DEV, "GetStreamSource", dev_GetStreamSource },
	{ I_DEV, "SetIndices", dev_SetIndices }, { I_DEV, "GetIndices", dev_GetIndices }, { I_DEV, "SetVertexShader", dev_SetVertexShader },
	{ I_DEV, "GetVertexShader", dev_GetVertexShader }, { I_DEV, "SetPixelShader", dev_SetPixelShader }, { I_DEV, "GetPixelShader", dev_GetPixelShader },
	{ I_DEV, "SetVertexShaderConstant", dev_SetVertexShaderConstant }, { I_DEV, "SetPixelShaderConstant", dev_SetPixelShaderConstant },
	{ I_DEV, "CreateVertexShader", dev_CreateVertexShader }, { I_DEV, "DeleteVertexShader", dev_DeleteVertexShader },
	{ I_DEV, "CreatePixelShader", dev_CreatePixelShader }, { I_DEV, "DeletePixelShader", dev_DeletePixelShader },
	{ I_DEV, "CreateVertexBuffer", dev_CreateVertexBuffer }, { I_DEV, "CreateIndexBuffer", dev_CreateIndexBuffer }, { I_DEV, "CreateTexture", dev_CreateTexture },
	{ I_DEV, "DrawPrimitive", dev_DrawPrimitive }, { I_DEV, "DrawIndexedPrimitive", dev_DrawIndexedPrimitive },
	{ I_DEV, "DrawPrimitiveUP", dev_DrawPrimitiveUP }, { I_DEV, "DrawIndexedPrimitiveUP", dev_DrawIndexedPrimitiveUP },
	{ I_VB, "Lock", buf_Lock }, { I_VB, "Unlock", buf_Unlock }, { I_VB, "GetDesc", buf_GetDesc },
	{ I_IB, "Lock", buf_Lock }, { I_IB, "Unlock", buf_Unlock }, { I_IB, "GetDesc", buf_GetDesc },
	{ I_TEX, "GetLevelCount", tex_GetLevelCount }, { I_TEX, "GetLevelDesc", tex_GetLevelDesc }, { I_TEX, "LockRect", tex_LockRect },
	{ I_TEX, "UnlockRect", tex_UnlockRect }, { I_TEX, "GetSurfaceLevel", tex_GetSurfaceLevel },
	{ I_DEV, "CopyRects", dev_CopyRects }, { I_SURF, "GetDesc", surf_GetDesc }, { I_SURF, "LockRect", surf_LockRect }, { I_SURF, "UnlockRect", surf_UnlockRect },
};

static u32 (*find_impl(int iface, const char *name))(void)
{
	for (u32 i = 0; i < sizeof impls / sizeof impls[0]; i++)
		if ((impls[i].iface == iface || impls[i].iface == -1) && !strcmp(impls[i].name, name)) return impls[i].fn;
	return NULL;
}

int gwg_d3d8_init(void)
{
	memset(objs, 0, sizeof objs);
	memset(vshaders, 0, sizeof vshaders); memset(pshaders, 0, sizeof pshaders);
	memset(&dev, 0, sizeof dev);
	live_objects = 0;
	u32 counts[NI] = { 0 };
#define X(i, s, m, a) if (counts[IFACE_##i] < (s) + 1) counts[IFACE_##i] = (s) + 1;
#include "d3d8_methods.h"
#undef X
	for (int k = 0; k < NI; k++) {
		vtable[k] = gwg_alloc(counts[k] * 4);
		if (!vtable[k]) return -1;
	}
	int bad = 0;
#define X(i, s, m, a) {                                                                        \
		u32 (*fn)(void) = find_impl(IFACE_##i, #m);                                            \
		const u32 stub = gwg_stub(#i "::" #m, a, fn ? fn : dflt_##i##_##m);                    \
		if (!stub) bad++;                                                                      \
		P(vtable[IFACE_##i] + 4 * (s), stub);                                                  \
	}
#include "d3d8_methods.h"
#undef X
	if (bad) { xsdk_log_write("d3d8: out of stubs (%d methods unbound)", bad); return -1; }
	return 0;
}

// Direct3DCreate8: the import's implementation.
u32 gwg_d3d8_create(void) { return obj_new(I_D3D8); }

// ---- self test: the calls the game makes, through the vtables the way translated code makes them ---------------------
static u32 vcall(u32 obj, u32 slot, u32 nargs, const u32 *args)
{
	u32 a[16], eax = 0xDEADBEEFu;
	a[0] = obj;
	for (u32 i = 0; i < nargs; i++) a[1 + i] = args[i];
	if (!gwg_call(G(G(obj) + 4 * slot), nargs + 1, a, &eax)) return 0xDEADBEEFu;
	return eax;
}
static int checks, bad_checks;
static void expect(bool ok, const char *what)
{
	checks++;
	if (!ok) { bad_checks++; xsdk_log_write("FAIL: d3d8: %s", what); }
}
// vtable slots, in the generated order (d3d8_methods.h)
enum {
	D3D_GetAdapterCount = 4, D3D_EnumAdapterModes = 7, D3D_CreateDevice = 15,
	DEV_Release = 2, DEV_GetDeviceCaps = 7, DEV_Present = 15, DEV_CreateTexture = 20, DEV_CreateVertexBuffer = 23, DEV_CreateIndexBuffer = 24,
	DEV_BeginScene = 34, DEV_EndScene = 35, DEV_Clear = 36, DEV_SetRenderState = 50, DEV_GetRenderState = 51,
	DEV_DrawPrimitive = 70, DEV_CreateVertexShader = 75, DEV_SetStreamSource = 83, DEV_CreatePixelShader = 87,
	TEX_GetLevelCount = 13, TEX_GetSurfaceLevel = 15, TEX_LockRect = 16, TEX_UnlockRect = 17, SURF_GetDesc = 8, VB_Lock = 11,
};

u32 gwg_d3d8_device(void) { return dev.self; }

// One frame the way a game does it, for the engine's display loop.
void gwg_d3d8_demo_frame(u32 argb)
{
	if (!dev.self) return;
	const u32 clear[] = { 0, 0, 1, argb, 0x3F800000, 0 };
	vcall(dev.self, DEV_BeginScene, 0, NULL);
	vcall(dev.self, DEV_Clear, 6, clear);
	{	// a Gouraud triangle through the whole path: shaders, declaration, constants, vertex upload, draw
		const u32 m = 0x1D4400;
		static bool made;
		if (!made && gpu.ready) {
			made = true;
			const u32 vs[] = { 0xFFFE0101, 1, 0xC00F0000, 0x90E40000, 1, 0xD00F0000, 0x90E40001, 0xFFFF };
			const u32 ps[] = { 0xFFFF0101, 1, 0x800F0000, 0x90E40000, 0xFFFF };
			const u32 decl[] = { 0x20000000, 0x40020000, 0x40040001, 0xFFFFFFFF };
			// clockwise on screen (top, bottom right, bottom left): D3D's default CULL_CCW keeps it
			const u32 vtx[] = { 0, 0x3F333333, 0x3F000000, 0xFFFF0000, 0x3F333333, 0xBF333333, 0x3F000000, 0xFF0000FF, 0xBF333333, 0xBF333333, 0x3F000000, 0xFF00FF00 };
			for (u32 i = 0; i < 8; i++) P(m + 0x00 + 4 * i, vs[i]);
			for (u32 i = 0; i < 5; i++) P(m + 0x40 + 4 * i, ps[i]);
			for (u32 i = 0; i < 4; i++) P(m + 0x80 + 4 * i, decl[i]);
			for (u32 i = 0; i < 12; i++) P(m + 0xC0 + 4 * i, vtx[i]);
			const u32 a[] = { m + 0x80, m, m + 0x100, 0 };
			vcall(dev.self, DEV_CreateVertexShader, 4, a);
			const u32 b[] = { m + 0x40, m + 0x104 };
			vcall(dev.self, DEV_CreatePixelShader, 2, b);
			dev.vs = G(m + 0x100); dev.ps = G(m + 0x104);
			xsdk_log_write("d3d8: demo triangle shaders vs %08x ps %u translated %d/%d", (unsigned)dev.vs, (unsigned)dev.ps,
				vshaders[dev.vs & 0x7FFFFFFF].loaded, pshaders[dev.ps].loaded);
		}
		static u32 tvs, tps;
		if (!tvs) { tvs = dev.vs; tps = dev.ps; }
		if (tvs && tps) { dev.vs = tvs; dev.ps = tps; const u32 d[] = { 4, 1, m + 0xC0, 16 }; vcall(dev.self, 72, 4, d); }
		// a textured quad: A8R8G8B8 checker, tex t0 * v0
		static u32 qvs, qps, qtex;
		if (!qvs && gpu.ready) {
			const u32 q = m + 0x200;
			const u32 vs[] = { 0xFFFE0101, 1, 0xC00F0000, 0x90E40000, 1, 0xD00F0000, 0x90E40001, 1, 0xE00F0000, 0x90E40002, 0xFFFF };
			const u32 ps[] = { 0xFFFF0101, 66, 0xB00F0000, 5, 0x800F0000, 0xB0E40000, 0x90E40000, 0xFFFF };
			const u32 decl[] = { 0x20000000, 0x40020000, 0x40040001, 0x40010002, 0xFFFFFFFF };
			for (u32 i = 0; i < 11; i++) P(q + 4 * i, vs[i]);
			for (u32 i = 0; i < 8; i++) P(q + 0x40 + 4 * i, ps[i]);
			for (u32 i = 0; i < 5; i++) P(q + 0x80 + 4 * i, decl[i]);
			const u32 a[] = { q + 0x80, q, q + 0xA0, 0 };
			vcall(dev.self, DEV_CreateVertexShader, 4, a);
			const u32 b[] = { q + 0x40, q + 0xA4 };
			vcall(dev.self, DEV_CreatePixelShader, 2, b);
			qvs = G(q + 0xA0); qps = G(q + 0xA4);
			const u32 ct[] = { 8, 8, 1, 0, F_A8R8G8B8, 1, q + 0xA8 };
			vcall(dev.self, DEV_CreateTexture, 7, ct);
			qtex = G(q + 0xA8);
			const u32 lk[] = { 0, q + 0xB0, 0, 0 };
			vcall(qtex, TEX_LockRect, 4, lk);
			const u32 bits = G(q + 0xB4);
			for (u32 y = 0; y < 8; y++) for (u32 x = 0; x < 8; x++) P(bits + 4 * (y * 8 + x), ((x ^ y) & 1) ? 0xFFFF8000 : 0xFF0080FF);
			const u32 f = 0x3F800000, z = 0x3F000000, W = 0x80FFFFFF;
			const u32 vtx[] = { 0x3F0CCCCD, 0x3F666666, z, W, 0, 0,   0x3F733333, 0x3F666666, z, W, f, 0,
			                    0x3F0CCCCD, 0x3DCCCCCD, z, W, 0, f,   0x3F733333, 0x3DCCCCCD, z, W, f, f };
			for (u32 i = 0; i < 24; i++) P(q + 0x100 + 4 * i, vtx[i]);
			obj_addref(qtex);
		}
		if (qvs && qtex) {
			const u32 sv = dev.vs, sp = dev.ps, st = dev.tex[0];
			dev.vs = qvs; dev.ps = qps; dev.tex[0] = qtex;
			dev.rs[27] = 1; dev.rs[19] = 5; dev.rs[20] = 6;                       // SRCALPHA, INVSRCALPHA: the checker is half transparent
			const u32 d[] = { 5, 2, m + 0x300, 24 }; vcall(dev.self, 72, 4, d);
			dev.vs = sv; dev.ps = sp; dev.tex[0] = st; dev.rs[27] = 0; dev.rs[19] = 2; dev.rs[20] = 1;
		}
	}
	vcall(dev.self, DEV_EndScene, 0, NULL);
	const u32 present[] = { 0, 0, 0, 0 };
	vcall(dev.self, DEV_Present, 4, present);
}

u32 gwg_d3d8_open_demo(void)
{
	const u32 d3d = gwg_d3d8_create();
	const u32 scratch = 0x1D4000;
	memset(gwg_guest() + scratch, 0, 0x100);
	P(scratch + 0, 1280); P(scratch + 4, 720); P(scratch + 8, F_X8R8G8B8); P(scratch + 12, 1);
	P(scratch + 28, 0); P(scratch + 32, 1); P(scratch + 36, F_D24S8);
	const u32 args[] = { 0, 1, 0, 0x20, scratch, scratch + 0x80 };
	if (vcall(d3d, D3D_CreateDevice, 6, args) != S_OK) return 0;
	return G(scratch + 0x80);
}

int gwg_d3d8_selftest(void)
{
	checks = bad_checks = 0;
	const u32 mem0 = 0x1D5000;                      // scratch cells in guest memory
	const u32 d3d = gwg_d3d8_create();
	expect(d3d != 0 && G(d3d) == vtable[I_D3D8], "Direct3DCreate8 returns an object with the IDirect3D8 vtable");
	expect(vcall(d3d, D3D_GetAdapterCount, 0, NULL) == 1, "GetAdapterCount");
	{ const u32 a[] = { 0, 0, mem0 }; expect(vcall(d3d, D3D_EnumAdapterModes, 3, a) == S_OK && G(mem0) == 640 && G(mem0 + 4) == 480, "EnumAdapterModes"); }
	{ const u32 a[] = { 0, 1, 0, 0x20, mem0, mem0 + 0x80 };
	  memset(gwg_guest() + mem0, 0, 0x100);
	  P(mem0, 640); P(mem0 + 4, 480); P(mem0 + 8, F_X8R8G8B8); P(mem0 + 12, 1); P(mem0 + 32, 1); P(mem0 + 36, F_D24S8);
	  expect(vcall(d3d, D3D_CreateDevice, 6, a) == S_OK && G(mem0 + 0x80) != 0, "CreateDevice"); }
	const u32 d = G(mem0 + 0x80);
	{ const u32 a[] = { mem0 + 0x100 }; expect(vcall(d, DEV_GetDeviceCaps, 1, a) == S_OK && G(mem0 + 0x100 + 196) == 0xFFFE0101 && G(mem0 + 0x100 + 204) == 0xFFFF0101, "GetDeviceCaps reports vs_1_1 and ps_1_1"); }
	// a texture: create, lock level 0, write, read back the same bytes
	{ const u32 a[] = { 64, 32, 0, 0, F_A4R4G4B4, 1, mem0 + 0x200 };
	  expect(vcall(d, DEV_CreateTexture, 7, a) == S_OK && G(mem0 + 0x200), "CreateTexture 64x32 A4R4G4B4 with a full mip chain"); }
	const u32 tex = G(mem0 + 0x200);
	expect(vcall(tex, TEX_GetLevelCount, 0, NULL) == 7, "GetLevelCount is 7 for 64x32");
	{ const u32 a[] = { 0, mem0 + 0x210, 0, 0 };
	  expect(vcall(tex, TEX_LockRect, 4, a) == S_OK && G(mem0 + 0x210) == 128, "LockRect level 0: pitch is 128 bytes");
	  const u32 bits = G(mem0 + 0x214);
	  gwg_guest()[bits + 5] = 0x5A;
	  const u32 un[] = { 0 };
	  vcall(tex, TEX_UnlockRect, 1, un);
	  const u32 a2[] = { 0, mem0 + 0x220, 0, 0 };
	  vcall(tex, TEX_LockRect, 4, a2);
	  expect(G(mem0 + 0x224) == bits && gwg_guest()[G(mem0 + 0x224) + 5] == 0x5A, "texels survive Unlock/Lock"); }
	{ const u32 a[] = { 3, mem0 + 0x230 };
	  expect(vcall(tex, TEX_GetSurfaceLevel, 2, a) == S_OK && G(mem0 + 0x230), "GetSurfaceLevel");
	  const u32 surf = G(mem0 + 0x230);
	  const u32 b[] = { mem0 + 0x240 };
	  vcall(surf, SURF_GetDesc, 1, b);
	  expect(G(mem0 + 0x240 + 24) == 8 && G(mem0 + 0x240 + 28) == 4, "level 3 of 64x32 is 8x4");
	  vcall(surf, 2, 0, NULL); }
	// buffers
	{ const u32 a[] = { 4096, 8, 0x102, 0, mem0 + 0x250 };
	  expect(vcall(d, DEV_CreateVertexBuffer, 5, a) == S_OK && G(mem0 + 0x250), "CreateVertexBuffer"); }
	const u32 vb = G(mem0 + 0x250);
	{ const u32 a[] = { 0, 0, mem0 + 0x254, 0 }; expect(vcall(vb, VB_Lock, 4, a) == S_OK && G(mem0 + 0x254) >= 0x800000, "VertexBuffer Lock returns guest memory"); }
	{ const u32 a[] = { 600, 0, 101, 0, mem0 + 0x258 }; expect(vcall(d, DEV_CreateIndexBuffer, 5, a) == S_OK, "CreateIndexBuffer"); }
	// state
	{ const u32 a[] = { 27, 1 }; vcall(d, DEV_SetRenderState, 2, a);
	  const u32 b[] = { 27, mem0 + 0x260 }; vcall(d, DEV_GetRenderState, 2, b);
	  expect(G(mem0 + 0x260) == 1, "SetRenderState / GetRenderState"); }
	// refcounts: SetStreamSource keeps the buffer alive across the game's own Release
	{ const u32 a[] = { 0, vb, 16 }; vcall(d, DEV_SetStreamSource, 3, a); }
	const u32 before = live_objects;
	vcall(vb, DEV_Release, 0, NULL);
	expect(live_objects == before, "a bound vertex buffer survives the game's Release");
	{ const u32 a[] = { 0, 0, 0 }; vcall(d, DEV_SetStreamSource, 3, a); }
	expect(live_objects == before - 1, "unbinding frees it");
	// a shader: the token stream is kept
	{ memset(gwg_guest() + mem0 + 0x300, 0, 64);
	  P(mem0 + 0x300, 0xFFFE0101); P(mem0 + 0x304, 0x00000001); P(mem0 + 0x308, 0xC00F0000); P(mem0 + 0x30C, 0x90E40000); P(mem0 + 0x310, 0xFFFF);
	  const u32 a[] = { 0, mem0 + 0x300, mem0 + 0x270, 0 };
	  expect(vcall(d, DEV_CreateVertexShader, 4, a) == S_OK && (G(mem0 + 0x270) & 0x80000000u) && vshaders[G(mem0 + 0x270) & 0x7FFFFFFF].count == 5, "CreateVertexShader keeps the 5 tokens");
	  expect(vshaders[G(mem0 + 0x270) & 0x7FFFFFFF].translated && vshaders[G(mem0 + 0x270) & 0x7FFFFFFF].container_bytes > 0, "vs_1_1 mov oPos, v0 translates and xsc compiles it"); }
	{ P(mem0 + 0x320, 0xFFFF0101); P(mem0 + 0x324, 0x00000001); P(mem0 + 0x328, 0x800F0000); P(mem0 + 0x32C, 0x90E40000); P(mem0 + 0x330, 0xFFFF);
	  const u32 a[] = { mem0 + 0x320, mem0 + 0x274 };
	  expect(vcall(d, DEV_CreatePixelShader, 2, a) == S_OK && pshaders[G(mem0 + 0x274)].count == 5, "CreatePixelShader keeps the tokens");
	  expect(pshaders[G(mem0 + 0x274)].translated, "ps_1_1 mov r0, v0 translates and xsc compiles it");
	  expect(vshaders[G(mem0 + 0x270) & 0x7FFFFFFF].loaded && pshaders[G(mem0 + 0x274)].loaded, "xsdk_shader_load accepts both");
	  { shader_t *pb = &pshaders[G(mem0 + 0x274)]; shader_t *pv = ps_alpha_variant(pb, 5);
	    expect(pv != pb && pv->loaded && pv->block_regs == 9, "alpha-test variant (GREATER) compiles with a 9-register constant block"); }
	  shader_t *v = &vshaders[G(mem0 + 0x270) & 0x7FFFFFFF];
	  v->decl[0] = 0x20000000; v->decl[1] = 0x40020000; v->decl_count = 2;       // stream 0, register 0 as FLOAT3
	  expect(shader_bind(v, &pshaders[G(mem0 + 0x274)], NULL) == 0, "vertex layout from a declaration, then link"); }
	// the frame
	{ const u32 a[] = { 0, 0, 1, 0xFF336699, 0x3F800000, 0 };
	  expect(vcall(d, DEV_BeginScene, 0, NULL) == S_OK, "BeginScene");
	  expect(vcall(d, DEV_BeginScene, 0, NULL) == D3DERR_INVALIDCALL, "a second BeginScene fails");
	  vcall(d, DEV_Clear, 6, a);
	  const u32 dp[] = { 4, 0, 2 }; vcall(d, DEV_DrawPrimitive, 3, dp);
	  expect(vcall(d, DEV_EndScene, 0, NULL) == S_OK, "EndScene");
	  const u32 p[] = { 0, 0, 0, 0 }; vcall(d, DEV_Present, 4, p);
	  expect(dev.frames == 1 && dev.draws == 1 && dev.prims == 2 && dev.clear_argb == 0xFF336699, "Present, Clear and DrawPrimitive were counted"); }
	xsdk_log_write("%s: d3d8 object layer: %d checks, %d failed", bad_checks ? "FAIL" : "PASS", checks, bad_checks);
	return bad_checks;
}
