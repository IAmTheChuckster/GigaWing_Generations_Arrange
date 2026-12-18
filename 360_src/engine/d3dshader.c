// Direct3D 8 shader bytecode (vs_1_1, ps_1_1) to SPIR-V, for xost's compiler (xsdk's xsc) to lower to Xenos microcode.
//
// The game builds its shaders with D3DX8 and hands the token streams to CreateVertexShader / CreatePixelShader; this
// turns one into a SPIR-V module of the shape xsc documents (xenos-toolchain/docs/xsc.md, "Interface conventions"):
//   vertex:  inputs v0..v15 at Location 0..15, oPos = gl_Position, oD0/oD1 at Location 0/1, oT0..oT3 at Location 2..5,
//            constants c0..c95 in one uniform block at set 0, binding 0 (the registers xsc gives a block, in order).
//   pixel:   v0/v1 at Location 0/1, t0..t3 at Location 2..5 (the same numbers, so a pair links by location), samplers 0..3
//            at bindings 0..3, constants c0..c7 in a block at set 0, binding 4, output r0 at Location 0.
// No xsdk or Xenos knowledge lives here, so it also builds on the PC, where tests/shader_test.py checks it against a
// reference interpreter and xsc's simulator.
#include <stdint.h>
#include <string.h>

#include "d3dshader.h"

typedef uint32_t u32;

// ---- SPIR-V words -------------------------------------------------------------------------------------------------
enum {
	OpExtInst = 12, OpExtInstImport = 11, OpMemoryModel = 14, OpEntryPoint = 15, OpExecutionMode = 16, OpCapability = 17,
	OpTypeVoid = 19, OpTypeBool = 20, OpTypeFloat = 22, OpTypeVector = 23, OpTypeImage = 25, OpTypeSampledImage = 27,
	OpTypeArray = 28, OpTypeStruct = 30, OpTypePointer = 32, OpTypeFunction = 33, OpConstant = 43, OpConstantComposite = 44,
	OpFunction = 54, OpFunctionEnd = 56, OpVariable = 59, OpLoad = 61, OpStore = 62, OpAccessChain = 65, OpDecorate = 71,
	OpMemberDecorate = 72, OpVectorShuffle = 79, OpCompositeConstruct = 80, OpCompositeExtract = 81, OpSampledImage = 86,
	OpImageSampleImplicitLod = 87, OpFNegate = 127, OpFAdd = 129, OpFSub = 131, OpFMul = 133, OpFDiv = 136, OpDot = 148,
	OpSelect = 169, OpFOrdLessThan = 184, OpFOrdGreaterThan = 186, OpFOrdGreaterThanEqual = 190, OpLabel = 248, OpReturn = 253,
	OpTypeInt = 21, OpConvertFToS = 110, OpIAdd = 128,
};
enum { SC_UNIFORM_CONSTANT = 0, SC_INPUT = 1, SC_UNIFORM = 2, SC_OUTPUT = 3, SC_FUNCTION = 7 };
enum { DEC_BLOCK = 2, DEC_ARRAY_STRIDE = 6, DEC_BUILTIN = 11, DEC_LOCATION = 30, DEC_BINDING = 33, DEC_SET = 34, DEC_OFFSET = 35 };
enum { G_FABS = 4, G_FLOOR = 8, G_FRACT = 10, G_EXP2 = 29, G_LOG2 = 30, G_INVSQRT = 32, G_FMIN = 37, G_FMAX = 40, G_FCLAMP = 43 };

#define MAXW 16384
typedef struct { u32 w[MAXW]; u32 n; } buf_t;

static struct {
	buf_t decor, types, vars, body;
	u32 bound;
	int pixel, alpha_func, rotate;
	const char *error;
	// type and constant ids
	u32 t_void, t_fn, t_float, t_v2, t_v3, t_v4, t_bool, t_bv4, t_int, t_uint;
	u32 p_func_v4, p_in_v4, p_out_v4, p_unif_v4;
	u32 t_image, t_sampled, p_uc_sampled, t_arr, t_struct, p_unif_struct;
	u32 glsl;
	u32 floats[64][2]; u32 nfloats;
	u32 ints[64][2]; u32 nints;
	u32 zero4, one4;
	// variables by register
	u32 a0, temp[16], tex[4], o_pos, o_col[2], o_tc[4];
	u32 in_var[16], in_color[2], in_tc[4];
	u32 consts_var, sampler_var[4];
	u32 out_color0;
	u32 gl_position;
	u32 tex_ready[4];
	u32 iface[48]; u32 niface;
	u32 defined[96]; u32 init[40]; u32 ninit;
	u32 version;
	d3dsh_info *info;
} S;

static u32 newid(void) { return S.bound++; }
static void put(buf_t *b, u32 v) { if (b->n < MAXW) b->w[b->n++] = v; else S.error = "shader too large"; }
static void op(buf_t *b, u32 opcode, u32 words) { put(b, (words << 16) | opcode); }

static u32 str_words(buf_t *b, const char *s)
{
	u32 n = (u32)strlen(s) + 1, words = (n + 3) / 4;
	for (u32 i = 0; i < words; i++) {
		u32 w = 0;
		for (u32 j = 0; j < 4; j++) { u32 k = i * 4 + j; if (k < n) w |= (u32)(unsigned char)s[k] << (8 * j); }
		if (b) put(b, w);
	}
	return words;
}

// ---- types and constants ------------------------------------------------------------------------------------------
static u32 type_vec(u32 comp, u32 n) { u32 id = newid(); op(&S.types, OpTypeVector, 4); put(&S.types, id); put(&S.types, comp); put(&S.types, n); return id; }
static u32 type_ptr(u32 sc, u32 t) { u32 id = newid(); op(&S.types, OpTypePointer, 4); put(&S.types, id); put(&S.types, sc); put(&S.types, t); return id; }

static u32 const_float(float f)
{
	u32 bits; memcpy(&bits, &f, 4);
	for (u32 i = 0; i < S.nfloats; i++) if (S.floats[i][0] == bits) return S.floats[i][1];
	u32 id = newid();
	op(&S.types, OpConstant, 4); put(&S.types, S.t_float); put(&S.types, id); put(&S.types, bits);
	if (S.nfloats < 64) { S.floats[S.nfloats][0] = bits; S.floats[S.nfloats][1] = id; S.nfloats++; }
	return id;
}
static u32 const_uint(u32 v)
{
	for (u32 i = 0; i < S.nints; i++) if (S.ints[i][0] == v) return S.ints[i][1];
	u32 id = newid();
	op(&S.types, OpConstant, 4); put(&S.types, S.t_uint); put(&S.types, id); put(&S.types, v);
	if (S.nints < 64) { S.ints[S.nints][0] = v; S.ints[S.nints][1] = id; S.nints++; }
	return id;
}
static u32 const_sint(u32 v)           // a signed 32-bit int constant (the type is made on first use)
{
	if (!S.t_int) { S.t_int = newid(); op(&S.types, OpTypeInt, 4); put(&S.types, S.t_int); put(&S.types, 32); put(&S.types, 1); }
	u32 id = newid();
	op(&S.types, OpConstant, 4); put(&S.types, S.t_int); put(&S.types, id); put(&S.types, v);
	return id;
}
static u32 const_vec4(float a, float b, float c, float d)
{
	const u32 x = const_float(a), y = const_float(b), z = const_float(c), w = const_float(d);
	u32 id = newid();
	op(&S.types, OpConstantComposite, 7); put(&S.types, S.t_v4); put(&S.types, id); put(&S.types, x); put(&S.types, y); put(&S.types, z); put(&S.types, w);
	return id;
}

// ---- body helpers -------------------------------------------------------------------------------------------------
static u32 emit1(u32 opcode, u32 type, u32 a) { u32 id = newid(); op(&S.body, opcode, 4); put(&S.body, type); put(&S.body, id); put(&S.body, a); return id; }
static u32 emit2(u32 opcode, u32 type, u32 a, u32 b) { u32 id = newid(); op(&S.body, opcode, 5); put(&S.body, type); put(&S.body, id); put(&S.body, a); put(&S.body, b); return id; }
static u32 glsl1(u32 inst, u32 a) { u32 id = newid(); op(&S.body, OpExtInst, 6); put(&S.body, S.t_v4); put(&S.body, id); put(&S.body, S.glsl); put(&S.body, inst); put(&S.body, a); return id; }
static u32 glsl2(u32 inst, u32 a, u32 b) { u32 id = newid(); op(&S.body, OpExtInst, 7); put(&S.body, S.t_v4); put(&S.body, id); put(&S.body, S.glsl); put(&S.body, inst); put(&S.body, a); put(&S.body, b); return id; }
static u32 glsl3(u32 inst, u32 a, u32 b, u32 c) { u32 id = newid(); op(&S.body, OpExtInst, 8); put(&S.body, S.t_v4); put(&S.body, id); put(&S.body, S.glsl); put(&S.body, inst); put(&S.body, a); put(&S.body, b); put(&S.body, c); return id; }
static u32 shuffle(u32 type, u32 a, u32 b, const u32 *idx, u32 n)
{
	u32 id = newid();
	op(&S.body, OpVectorShuffle, 5 + n); put(&S.body, type); put(&S.body, id); put(&S.body, a); put(&S.body, b);
	for (u32 i = 0; i < n; i++) put(&S.body, idx[i]);
	return id;
}
static u32 extract(u32 v, u32 i) { u32 id = newid(); op(&S.body, OpCompositeExtract, 5); put(&S.body, S.t_float); put(&S.body, id); put(&S.body, v); put(&S.body, i); return id; }
static u32 splat(u32 f) { u32 id = newid(); op(&S.body, OpCompositeConstruct, 7); put(&S.body, S.t_v4); put(&S.body, id); put(&S.body, f); put(&S.body, f); put(&S.body, f); put(&S.body, f); return id; }
static u32 swz(u32 v, u32 a, u32 b, u32 c, u32 d) { const u32 idx[4] = { a, b, c, d }; return shuffle(S.t_v4, v, v, idx, 4); }
static u32 dot_n(u32 a, u32 b, int n)                      // dp3 / dp4, the scalar spread to a vec4
{
	u32 x = a, y = b;
	if (n == 3) { const u32 idx[3] = { 0, 1, 2 }; x = shuffle(S.t_v3, a, a, idx, 3); y = shuffle(S.t_v3, b, b, idx, 3); }
	u32 id = newid();
	op(&S.body, OpDot, 5); put(&S.body, S.t_float); put(&S.body, id); put(&S.body, x); put(&S.body, y);
	return splat(id);
}
static u32 var_new(buf_t *b, u32 type_ptr_id, u32 sc, u32 init)
{
	u32 id = newid();
	op(b, OpVariable, init ? 5 : 4); put(b, type_ptr_id); put(b, id); put(b, sc);
	if (init) put(b, init);
	return id;
}
static void decorate(u32 id, u32 dec, u32 val, int has_val)
{
	op(&S.decor, OpDecorate, has_val ? 4 : 3); put(&S.decor, id); put(&S.decor, dec); if (has_val) put(&S.decor, val);
}
static void iface_add(u32 id) { if (S.niface < 48) S.iface[S.niface++] = id; }

// ---- registers ----------------------------------------------------------------------------------------------------
enum { R_TEMP = 0, R_INPUT = 1, R_CONST = 2, R_ADDR = 3, R_RASTOUT = 4, R_ATTROUT = 5, R_OUTPUT = 6 };

static u32 temp_var(u32 n)
{
	if (n >= 16) { S.error = "temporary register out of range"; return 0; }
	if (!S.temp[n]) { S.temp[n] = var_new(&S.vars, S.p_func_v4, SC_FUNCTION, 0); S.init[S.ninit++] = S.temp[n]; }
	return S.temp[n];
}
static u32 input_var(u32 *slot, u32 location)
{
	if (!*slot) {
		*slot = var_new(&S.types, S.p_in_v4, SC_INPUT, 0);
		decorate(*slot, DEC_LOCATION, location, 1);
		iface_add(*slot);
	}
	return *slot;
}
static u32 out_local(u32 *slot) { if (!*slot) { *slot = var_new(&S.vars, S.p_func_v4, SC_FUNCTION, 0); S.init[S.ninit++] = *slot; } return *slot; }

static u32 tex_var(u32 n)             // a pixel shader's t register: starts as the interpolated texcoord
{
	if (!S.tex[n]) {
		S.tex[n] = var_new(&S.vars, S.p_func_v4, SC_FUNCTION, 0); S.init[S.ninit++] = S.tex[n];
		const u32 in = input_var(&S.in_tc[n], 2 + n);
		const u32 v = emit1(OpLoad, S.t_v4, in);
		op(&S.body, OpStore, 3); put(&S.body, S.tex[n]); put(&S.body, v);
		S.info->inputs |= 1u << (2 + n);
	}
	return S.tex[n];
}

static u32 consts_block(void)
{
	if (S.consts_var) return S.consts_var;
	const u32 n = S.pixel ? (S.alpha_func ? 9 : 8) : 96;       // a pixel shader with an alpha test reads its reference from c8.x
	S.t_arr = newid();
	const u32 len = const_uint(n);
	op(&S.types, OpTypeArray, 4); put(&S.types, S.t_arr); put(&S.types, S.t_v4); put(&S.types, len);
	decorate(S.t_arr, DEC_ARRAY_STRIDE, 16, 1);
	S.t_struct = newid();
	op(&S.types, OpTypeStruct, 3); put(&S.types, S.t_struct); put(&S.types, S.t_arr);
	decorate(S.t_struct, DEC_BLOCK, 0, 0);
	op(&S.decor, OpMemberDecorate, 5); put(&S.decor, S.t_struct); put(&S.decor, 0); put(&S.decor, DEC_OFFSET); put(&S.decor, 0);
	S.p_unif_struct = type_ptr(SC_UNIFORM, S.t_struct);
	S.p_unif_v4 = type_ptr(SC_UNIFORM, S.t_v4);
	S.consts_var = var_new(&S.types, S.p_unif_struct, SC_UNIFORM, 0);
	decorate(S.consts_var, DEC_SET, 0, 1);
	decorate(S.consts_var, DEC_BINDING, S.pixel ? 4 : 0, 1);
	return S.consts_var;
}

// the vertex shader's address register: a vec4 variable whose x holds the floored value written to a0
static u32 a0_var(void)
{
	if (!S.a0) { S.a0 = var_new(&S.vars, S.p_func_v4, SC_FUNCTION, 0); S.init[S.ninit++] = S.a0; }
	return S.a0;
}
// c[n + a0.x], clamped to the constant array
static u32 load_const_rel(u32 n)
{
	if (S.pixel) { S.error = "relative addressing in a pixel shader"; return 0; }
	if (n >= 96) { S.error = "constant register out of range"; return 0; }
	const u32 var = consts_block();
	u32 a = emit1(OpLoad, S.t_v4, a0_var());
	a = glsl2(G_FMAX, a, S.zero4);
	const float top = (float)(95 - n);
	a = glsl2(G_FMIN, a, const_vec4(top, top, top, top));
	const u32 whole = emit1(OpConvertFToS, S.t_int ? S.t_int : (const_sint(0), S.t_int), extract(a, 0));
	const u32 idx = n ? emit2(OpIAdd, S.t_int, whole, const_sint(n)) : whole;
	const u32 id = newid();
	op(&S.body, OpAccessChain, 6); put(&S.body, S.p_unif_v4); put(&S.body, id); put(&S.body, var); put(&S.body, const_uint(0)); put(&S.body, idx);
	return emit1(OpLoad, S.t_v4, id);
}

static u32 load_const(u32 n)
{
	if (S.defined[n < 96 ? n : 0] && n < 96) return S.defined[n];
	if (n >= (S.pixel ? 8u : 96u)) { S.error = "constant register out of range"; return 0; }
	const u32 var = consts_block();
	u32 id = newid();
	op(&S.body, OpAccessChain, 6); put(&S.body, S.p_unif_v4); put(&S.body, id); put(&S.body, var); put(&S.body, const_uint(0)); put(&S.body, const_uint(n));
	u32 v = emit1(OpLoad, S.t_v4, id);
	if (S.pixel) v = glsl3(G_FCLAMP, v, const_vec4(-1, -1, -1, -1), S.one4);
	return v;
}

// ---- tokens ---------------------------------------------------------------------------------------------------------
static u32 reg_type(u32 t) { return ((t >> 28) & 7) | ((t >> 8) & 0x18); }
static u32 reg_num(u32 t) { return t & 0x7FF; }

static u32 load_reg(u32 type, u32 n)
{
	switch (type) {
	case R_TEMP: return emit1(OpLoad, S.t_v4, temp_var(n));
	case R_CONST: return load_const(n);
	case R_INPUT:
		if (S.pixel) {                                // v0, v1: the colours
			if (n > 1) { S.error = "pixel colour register out of range"; return 0; }
			S.info->inputs |= 1u << n;
			return emit1(OpLoad, S.t_v4, input_var(&S.in_color[n], n));
		}
		if (n > 15) { S.error = "vertex input out of range"; return 0; }
		if (S.info->declared && !(S.info->declared >> n & 1)) return S.zero4;      // not in the declaration: D3D reads zeros
		S.info->inputs |= 1u << n;
		{
			const u32 v = emit1(OpLoad, S.t_v4, input_var(&S.in_var[n], n));
			const u32 c = S.info->ncomp[n];
			if (c < 1 || c > 3) return v;
			const u32 defaults = const_vec4(0, 0, 0, 1);                 // D3D fills the floats a declaration doesn't give with 0, 0, 0, 1
			const u32 idx[4] = { 0 < c ? 0 : 4, 1 < c ? 1 : 5, 2 < c ? 2 : 6, 7 };
			return shuffle(S.t_v4, v, defaults, idx, 4);
		}
	case R_ADDR:
		if (S.pixel) { if (n > 3) { S.error = "texture register out of range"; return 0; } return emit1(OpLoad, S.t_v4, tex_var(n)); }
		return emit1(OpLoad, S.t_v4, a0_var());
	default: S.error = "unsupported source register type"; return 0;
	}
}

static u32 source(u32 token)
{
	if (S.error) return 0;
	u32 v;
	if (token & (1u << 13)) {                                       // relative addressing: c[n + a0.x]
		if (reg_type(token) != R_CONST) { S.error = "relative addressing of something other than a constant"; return 0; }
		v = load_const_rel(reg_num(token));
	} else v = load_reg(reg_type(token), reg_num(token));
	if (S.error) return 0;
	const u32 sw = (token >> 16) & 0xFF;
	if (sw != 0xE4) v = swz(v, sw & 3, (sw >> 2) & 3, (sw >> 4) & 3, (sw >> 6) & 3);
	const u32 mod = (token >> 24) & 15;
	switch (mod) {
	case 0: break;
	case 1: v = emit1(OpFNegate, S.t_v4, v); break;
	case 2: v = emit2(OpFSub, S.t_v4, v, const_vec4(.5f, .5f, .5f, .5f)); break;                         // _bias
	case 3: v = emit1(OpFNegate, S.t_v4, emit2(OpFSub, S.t_v4, v, const_vec4(.5f, .5f, .5f, .5f))); break;
	case 4: v = emit2(OpFMul, S.t_v4, emit2(OpFSub, S.t_v4, v, const_vec4(.5f, .5f, .5f, .5f)), const_vec4(2, 2, 2, 2)); break;   // _bx2
	case 5: v = emit1(OpFNegate, S.t_v4, emit2(OpFMul, S.t_v4, emit2(OpFSub, S.t_v4, v, const_vec4(.5f, .5f, .5f, .5f)), const_vec4(2, 2, 2, 2))); break;
	case 6: v = emit2(OpFSub, S.t_v4, S.one4, v); break;                                                   // 1 - x
	case 7: v = emit2(OpFMul, S.t_v4, v, const_vec4(2, 2, 2, 2)); break;                                   // x2
	case 8: v = emit1(OpFNegate, S.t_v4, emit2(OpFMul, S.t_v4, v, const_vec4(2, 2, 2, 2))); break;
	case 11: v = glsl1(G_FABS, v); break;
	case 12: v = emit1(OpFNegate, S.t_v4, glsl1(G_FABS, v)); break;
	default: S.error = "unsupported source modifier"; return 0;
	}
	return v;
}

static void write_slot(u32 var, u32 mask, u32 value)
{
	if (mask == 15) { op(&S.body, OpStore, 3); put(&S.body, var); put(&S.body, value); return; }
	const u32 old = emit1(OpLoad, S.t_v4, var);
	u32 idx[4];
	for (u32 i = 0; i < 4; i++) idx[i] = (mask >> i & 1) ? 4 + i : i;
	const u32 merged = shuffle(S.t_v4, old, value, idx, 4);
	op(&S.body, OpStore, 3); put(&S.body, var); put(&S.body, merged);
}

// The destination of an instruction: applies the result modifiers and writes the masked channels.
static void dest(u32 token, u32 value)
{
	if (S.error) return;
	u32 mask = (token >> 16) & 15;
	const u32 mods = (token >> 20) & 15;
	int shift = (token >> 24) & 15; if (shift > 7) shift -= 16;
	if (shift > 0) { const float f = (float)(1 << shift); value = emit2(OpFMul, S.t_v4, value, const_vec4(f, f, f, f)); }
	else if (shift < 0) { const float f = 1.0f / (float)(1 << -shift); value = emit2(OpFMul, S.t_v4, value, const_vec4(f, f, f, f)); }
	if (mods & 1) value = glsl3(G_FCLAMP, value, S.zero4, S.one4);
	const u32 type = reg_type(token), n = reg_num(token);
	switch (type) {
	case R_TEMP: write_slot(temp_var(n), mask, value); return;
	case R_ADDR:
		if (S.pixel && n < 4) { write_slot(tex_var(n), mask, value); return; }
		if (!S.pixel && n == 0) { write_slot(a0_var(), mask, glsl1(G_FLOOR, value)); return; }       // a0 takes whole numbers
		S.error = "address register out of range"; return;
	case R_RASTOUT:
		if (!S.pixel && n == 0) { write_slot(out_local(&S.o_pos), mask, value); S.info->outputs |= 1u << 8; return; }
		S.error = "oFog and oPts are not supported"; return;
	case R_ATTROUT:
		if (!S.pixel && n < 2) { write_slot(out_local(&S.o_col[n]), mask, value); S.info->outputs |= 1u << n; return; }
		S.error = "colour output out of range"; return;
	case R_OUTPUT:
		if (!S.pixel && n < 4) { write_slot(out_local(&S.o_tc[n]), mask, value); S.info->outputs |= 1u << (2 + n); return; }
		if (!S.pixel && n < 8) return;               // oT4..oT7: a ps_1_x shader only reads t0..t3, so these are dead
		S.error = "texcoord output out of range"; return;
	default: S.error = "unsupported destination register type"; return;
	}
}

static u32 scalar_of(u32 v) { return extract(v, 0); }         // the replicated component a scalar instruction reads

// ---- instructions -----------------------------------------------------------------------------------------------------
static int ntokens(u32 opcode)
{
	switch (opcode) {
	case 0: return 0;
	case 1: case 6: case 7: case 14: case 15: case 16: case 19: case 32: case 33: return 2;
	case 2: case 3: case 5: case 8: case 9: case 10: case 11: case 12: case 13: case 17: case 20: case 21: case 22: case 23: case 24: return 3;
	case 4: case 18: return 4;
	case 64: case 65: case 66: return 1;
	case 80: case 88: return 4;
	case 81: return 5;
	default: return -1;
	}
}

static void instruction(u32 opcode, const u32 *t, int pairing)
{
	(void)pairing;
	if (S.error) return;
	switch (opcode) {
	case 0: return;
	case 1: dest(t[0], source(t[1])); return;
	case 2: { u32 a = source(t[1]), b = source(t[2]); dest(t[0], emit2(OpFAdd, S.t_v4, a, b)); return; }
	case 3: { u32 a = source(t[1]), b = source(t[2]); dest(t[0], emit2(OpFSub, S.t_v4, a, b)); return; }
	case 5: { u32 a = source(t[1]), b = source(t[2]); dest(t[0], emit2(OpFMul, S.t_v4, a, b)); return; }
	case 4: { u32 a = source(t[1]), b = source(t[2]), c = source(t[3]); dest(t[0], emit2(OpFAdd, S.t_v4, emit2(OpFMul, S.t_v4, a, b), c)); return; }
	case 8: { u32 a = source(t[1]), b = source(t[2]); dest(t[0], dot_n(a, b, 3)); return; }
	case 9: { u32 a = source(t[1]), b = source(t[2]); dest(t[0], dot_n(a, b, 4)); return; }
	case 10: { u32 a = source(t[1]), b = source(t[2]); dest(t[0], glsl2(G_FMIN, a, b)); return; }
	case 11: { u32 a = source(t[1]), b = source(t[2]); dest(t[0], glsl2(G_FMAX, a, b)); return; }
	case 12: case 13: {                                          // slt, sge
		u32 a = source(t[1]), b = source(t[2]);
		const u32 c = emit2(opcode == 12 ? OpFOrdLessThan : OpFOrdGreaterThanEqual, S.t_bv4, a, b);
		u32 id = newid();
		op(&S.body, OpSelect, 6); put(&S.body, S.t_v4); put(&S.body, id); put(&S.body, c); put(&S.body, S.one4); put(&S.body, S.zero4);
		dest(t[0], id); return;
	}
	case 6: { u32 a = scalar_of(source(t[1])); u32 id = emit2(OpFDiv, S.t_float, const_float(1.0f), a); dest(t[0], splat(id)); return; }
	case 7: { u32 a = source(t[1]); dest(t[0], glsl1(G_INVSQRT, glsl1(G_FABS, a))); return; }
	case 14: case 32: { u32 a = source(t[1]); dest(t[0], glsl1(G_EXP2, a)); return; }
	case 15: case 33: { u32 a = source(t[1]); dest(t[0], glsl1(G_LOG2, glsl1(G_FABS, a))); return; }
	case 19: { u32 a = source(t[1]); dest(t[0], glsl1(G_FRACT, a)); return; }
	case 17: {                                                    // dst: (1, a.y*b.y, a.z, b.w)
		u32 a = source(t[1]), b = source(t[2]);
		const u32 ay = extract(a, 1), by = extract(b, 1), az = extract(a, 2), bw = extract(b, 3);
		u32 m = newid(); op(&S.body, OpFMul, 5); put(&S.body, S.t_float); put(&S.body, m); put(&S.body, ay); put(&S.body, by);
		u32 id = newid();
		op(&S.body, OpCompositeConstruct, 7); put(&S.body, S.t_v4); put(&S.body, id); put(&S.body, const_float(1.0f)); put(&S.body, m); put(&S.body, az); put(&S.body, bw);
		dest(t[0], id); return;
	}
	case 18: {                                                    // lrp: d = s0*(s1-s2)+s2
		u32 a = source(t[1]), b = source(t[2]), c = source(t[3]);
		dest(t[0], emit2(OpFAdd, S.t_v4, emit2(OpFMul, S.t_v4, a, emit2(OpFSub, S.t_v4, b, c)), c)); return;
	}
	case 20: case 21: case 22: case 23: case 24: {              // m4x4, m4x3, m3x4, m3x3, m3x2
		const int dim = (opcode == 20 || opcode == 21) ? 4 : 3;
		const int rows = opcode == 20 ? 4 : opcode == 21 ? 3 : opcode == 22 ? 4 : opcode == 23 ? 3 : 2;
		u32 a = source(t[1]);
		const u32 base = reg_num(t[2]);
		if (S.error) return;
		if (reg_type(t[2]) != R_CONST) { S.error = "matrix instruction needs constant registers"; return; }
		u32 comp[4];
		for (int r = 0; r < rows; r++) {
			const u32 row = load_const(base + r);
			const u32 d = dot_n(a, row, dim);
			comp[r] = extract(d, 0);
		}
		for (int r = rows; r < 4; r++) comp[r] = const_float(0.0f);
		u32 id = newid();
		op(&S.body, OpCompositeConstruct, 7); put(&S.body, S.t_v4); put(&S.body, id); put(&S.body, comp[0]); put(&S.body, comp[1]); put(&S.body, comp[2]); put(&S.body, comp[3]);
		dest(t[0], id); return;
	}
	case 80: {                                                    // cnd: s0.a > 0.5 ? s1 : s2
		u32 a = source(t[1]), b = source(t[2]), c = source(t[3]);
		const u32 half = const_vec4(.5f, .5f, .5f, .5f);
		const u32 cond = emit2(OpFOrdGreaterThan, S.t_bv4, swz(a, 3, 3, 3, 3), half);
		u32 id = newid();
		op(&S.body, OpSelect, 6); put(&S.body, S.t_v4); put(&S.body, id); put(&S.body, cond); put(&S.body, b); put(&S.body, c);
		dest(t[0], id); return;
	}
	case 88: {                                                    // cmp: s0 >= 0 ? s1 : s2
		u32 a = source(t[1]), b = source(t[2]), c = source(t[3]);
		const u32 cond = emit2(OpFOrdGreaterThanEqual, S.t_bv4, a, S.zero4);
		u32 id = newid();
		op(&S.body, OpSelect, 6); put(&S.body, S.t_v4); put(&S.body, id); put(&S.body, cond); put(&S.body, b); put(&S.body, c);
		dest(t[0], id); return;
	}
	case 66: {                                                    // tex tN
		if (!S.pixel || reg_type(t[0]) != R_ADDR || reg_num(t[0]) > 3) { S.error = "tex outside a pixel shader's t registers"; return; }
		const u32 n = reg_num(t[0]);
		if (!S.sampler_var[n]) {
			if (!S.t_image) {
				S.t_image = newid();
				op(&S.types, OpTypeImage, 9); put(&S.types, S.t_image); put(&S.types, S.t_float); put(&S.types, 1); put(&S.types, 0); put(&S.types, 0); put(&S.types, 0); put(&S.types, 1); put(&S.types, 0);
				S.t_sampled = newid();
				op(&S.types, OpTypeSampledImage, 3); put(&S.types, S.t_sampled); put(&S.types, S.t_image);
				S.p_uc_sampled = type_ptr(SC_UNIFORM_CONSTANT, S.t_sampled);
			}
			S.sampler_var[n] = var_new(&S.types, S.p_uc_sampled, SC_UNIFORM_CONSTANT, 0);
			decorate(S.sampler_var[n], DEC_SET, 0, 1);
			decorate(S.sampler_var[n], DEC_BINDING, n, 1);
			S.info->samplers |= 1u << n;
		}
		const u32 coord4 = emit1(OpLoad, S.t_v4, tex_var(n));
		const u32 xy[2] = { 0, 1 };
		const u32 coord = shuffle(S.t_v2, coord4, coord4, xy, 2);
		const u32 image = emit1(OpLoad, S.t_sampled, S.sampler_var[n]);
		u32 id = newid();
		op(&S.body, OpImageSampleImplicitLod, 5); put(&S.body, S.t_v4); put(&S.body, id); put(&S.body, image); put(&S.body, coord);
		write_slot(tex_var(n), 15, id);
		return;
	}
	case 64: (void)tex_var(reg_num(t[0])); return;              // texcoord tN: the interpolated coordinate is already in tN
	default: S.error = "unsupported instruction"; return;
	}
}

// ---- the module -----------------------------------------------------------------------------------------------------
int d3dsh_translate(const u32 *tokens, u32 count, int pixel, int alpha_func, u32 *out, u32 out_words, d3dsh_info *info)
{
	memset(&S, 0, sizeof S);
	const u32 declared = info->declared;
	uint8_t ncomp[16]; memcpy(ncomp, info->ncomp, 16);
	memset(info, 0, sizeof *info);
	info->declared = declared; memcpy(info->ncomp, ncomp, 16);
	S.info = info;
	S.pixel = pixel;
	S.alpha_func = pixel ? alpha_func : 0;
	S.rotate = pixel ? 0 : alpha_func;                     // vertex shaders: 1 or 2 turns the output position a quarter turn
	S.bound = 1;
	S.version = tokens[0];
	if (tokens[0] != (pixel ? 0xFFFF0101u : 0xFFFE0101u)) { info->error = "only vs_1_1 and ps_1_1 are supported"; return -1; }

	// types
	S.t_void = newid(); op(&S.types, OpTypeVoid, 2); put(&S.types, S.t_void);
	S.t_fn = newid(); op(&S.types, OpTypeFunction, 3); put(&S.types, S.t_fn); put(&S.types, S.t_void);
	S.t_float = newid(); op(&S.types, OpTypeFloat, 3); put(&S.types, S.t_float); put(&S.types, 32);
	S.t_uint = newid(); op(&S.types, OpTypeInt, 4); put(&S.types, S.t_uint); put(&S.types, 32); put(&S.types, 0);
	S.t_v2 = type_vec(S.t_float, 2); S.t_v3 = type_vec(S.t_float, 3); S.t_v4 = type_vec(S.t_float, 4);
	S.t_bool = newid(); op(&S.types, OpTypeBool, 2); put(&S.types, S.t_bool);
	S.t_bv4 = type_vec(S.t_bool, 4);
	S.p_func_v4 = type_ptr(SC_FUNCTION, S.t_v4);
	S.p_in_v4 = type_ptr(SC_INPUT, S.t_v4);
	S.p_out_v4 = type_ptr(SC_OUTPUT, S.t_v4);
	S.zero4 = const_vec4(0, 0, 0, 0);
	S.one4 = const_vec4(1, 1, 1, 1);
	S.glsl = newid();

	// pass over the tokens, `def` first so a constant read before its definition still sees it
	const u32 *const end = tokens + count;
	const u32 *p = tokens + 1;
	for (;;) {
		if (p >= end) { info->error = "unterminated token stream"; return -1; }
		const u32 w = *p;
		if (w == 0xFFFF) break;
		const u32 opcode = w & 0xFFFF;
		if (opcode == 0xFFFE) { p += 1 + ((w >> 16) & 0x7FFF); continue; }
		const int n = ntokens(opcode);
		if (n < 0) { info->error = "unknown instruction"; return -1; }
		if (p + 1 + n > end) { info->error = "truncated instruction"; return -1; }
		if (opcode == 81) {
			const u32 c = reg_num(p[1]);
			if (reg_type(p[1]) != R_CONST || c >= 96) { info->error = "def of a non-constant"; return -1; }
			float f[4];
			memcpy(f, p + 2, 16);
			S.defined[c] = const_vec4(f[0], f[1], f[2], f[3]);
		}
		p += 1 + n;
	}
	p = tokens + 1;
	for (;;) {
		const u32 w = *p;
		if (w == 0xFFFF) break;
		if (p + 1 + (ntokens(w & 0xFFFF) < 0 ? 0 : ntokens(w & 0xFFFF)) > end) { info->error = "truncated instruction"; return -1; }
		const u32 opcode = w & 0xFFFF;
		if (opcode == 0xFFFE) { p += 1 + ((w >> 16) & 0x7FFF); continue; }
		const int n = ntokens(opcode);
		if (opcode != 81) instruction(opcode, p + 1, (int)(w >> 30 & 1));
		if (S.error) { info->error = S.error; return -1; }
		p += 1 + n;
	}

	// outputs: copy the locals the shader wrote to the real outputs
	if (pixel) {
		const u32 r0 = emit1(OpLoad, S.t_v4, temp_var(0));
		const u32 clamped = glsl3(G_FCLAMP, r0, S.zero4, S.one4);
		if (S.alpha_func >= 1 && S.alpha_func <= 7) {         // D3DCMP_NEVER..GREATEREQUAL: kill the pixel when alpha FUNC ref fails
			const u32 var = consts_block();
			const u32 ac = newid();
			op(&S.body, OpAccessChain, 6); put(&S.body, S.p_unif_v4); put(&S.body, ac); put(&S.body, var); put(&S.body, const_uint(0)); put(&S.body, const_uint(8));
			const u32 aref = extract(emit1(OpLoad, S.t_v4, ac), 0);
			const u32 alpha = extract(clamped, 3);
			static const u32 cmp[8] = { 0, 188, 190, 182, 186, 188, 180, 184 };   // indexed by D3DCMP: the test that fails it, for `if (fail) discard`
			const u32 cond = newid();
			op(&S.body, cmp[S.alpha_func], 5); put(&S.body, S.t_bool); put(&S.body, cond); put(&S.body, alpha); put(&S.body, S.alpha_func == 1 ? alpha : aref);
			const u32 merge = newid(), kill = newid();
			op(&S.body, 247, 3); put(&S.body, merge); put(&S.body, 0);            // OpSelectionMerge
			op(&S.body, 250, 4); put(&S.body, cond); put(&S.body, kill); put(&S.body, merge);   // OpBranchConditional: fail -> kill
			op(&S.body, OpLabel, 2); put(&S.body, kill);
			op(&S.body, 252, 1);                                                  // OpKill
			op(&S.body, OpLabel, 2); put(&S.body, merge);
		}
		S.out_color0 = var_new(&S.types, S.p_out_v4, SC_OUTPUT, 0);
		decorate(S.out_color0, DEC_LOCATION, 0, 1);
		iface_add(S.out_color0);
		op(&S.body, OpStore, 3); put(&S.body, S.out_color0); put(&S.body, clamped);
	} else {
		if (!S.o_pos) { info->error = "the vertex shader never writes oPos"; return -1; }
		S.gl_position = var_new(&S.types, S.p_out_v4, SC_OUTPUT, 0);
		decorate(S.gl_position, DEC_BUILTIN, 0, 1);
		iface_add(S.gl_position);
		{
			u32 pv = emit1(OpLoad, S.t_v4, S.o_pos);
			if (S.rotate == 1 || S.rotate == 2) {
				// a quarter turn in clip space: 2 is (x, y) -> (y, -x), 1 is (x, y) -> (-y, x); z and w stay
				const u32 x = extract(pv, 0), y = extract(pv, 1), z = extract(pv, 2), w = extract(pv, 3);
				const u32 nx = emit1(OpFNegate, S.t_float, x), ny = emit1(OpFNegate, S.t_float, y);
				const u32 id = newid();
				op(&S.body, OpCompositeConstruct, 7); put(&S.body, S.t_v4); put(&S.body, id);
				put(&S.body, S.rotate == 2 ? y : ny); put(&S.body, S.rotate == 2 ? nx : x); put(&S.body, z); put(&S.body, w);
				pv = id;
			}
			op(&S.body, OpStore, 3); put(&S.body, S.gl_position); put(&S.body, pv);
		}
		u32 *slots[6] = { &S.o_col[0], &S.o_col[1], &S.o_tc[0], &S.o_tc[1], &S.o_tc[2], &S.o_tc[3] };
		for (u32 i = 0; i < 6; i++) {
			if (!*slots[i]) continue;
			const u32 o = var_new(&S.types, S.p_out_v4, SC_OUTPUT, 0);
			decorate(o, DEC_LOCATION, i, 1);
			iface_add(o);
			{ const u32 lv = emit1(OpLoad, S.t_v4, *slots[i]); op(&S.body, OpStore, 3); put(&S.body, o); put(&S.body, lv); }
		}
	}
	if (S.error) { info->error = S.error; return -1; }

	// assemble: header, capability, GLSL.std.450, memory model, entry point, execution mode, decorations, types, function
	const u32 fn = newid(), label = newid(), main_id = fn;
	buf_t head = { .n = 0 };
	put(&head, 0x07230203u); put(&head, 0x00010000u); put(&head, 0); put(&head, 0); put(&head, 0);   // bound filled in below
	op(&head, OpCapability, 2); put(&head, 1);
	op(&head, OpExtInstImport, 2 + str_words(NULL, "GLSL.std.450")); put(&head, S.glsl); str_words(&head, "GLSL.std.450");
	op(&head, OpMemoryModel, 3); put(&head, 0); put(&head, 1);
	op(&head, OpEntryPoint, 3 + str_words(NULL, "main") + S.niface);
	put(&head, pixel ? 4 : 0); put(&head, main_id); str_words(&head, "main");
	for (u32 i = 0; i < S.niface; i++) put(&head, S.iface[i]);
	if (pixel) { op(&head, OpExecutionMode, 3); put(&head, main_id); put(&head, 7); }

	u32 total = head.n + S.decor.n + S.types.n + 5 + 2 + S.vars.n + 3 * S.ninit + S.body.n + 2;
	if (total > out_words) { info->error = "output buffer too small"; return -1; }
	u32 n = 0;
	for (u32 i = 0; i < head.n; i++) out[n++] = head.w[i];
	for (u32 i = 0; i < S.decor.n; i++) out[n++] = S.decor.w[i];
	for (u32 i = 0; i < S.types.n; i++) out[n++] = S.types.w[i];
	out[n++] = (5u << 16) | OpFunction; out[n++] = S.t_void; out[n++] = fn; out[n++] = 0; out[n++] = S.t_fn;
	out[n++] = (2u << 16) | OpLabel; out[n++] = label;
	for (u32 i = 0; i < S.vars.n; i++) out[n++] = S.vars.w[i];
	for (u32 i = 0; i < S.ninit; i++) { out[n++] = (3u << 16) | OpStore; out[n++] = S.init[i]; out[n++] = S.zero4; }
	for (u32 i = 0; i < S.body.n; i++) out[n++] = S.body.w[i];
	out[n++] = (1u << 16) | OpReturn;
	out[n++] = (1u << 16) | OpFunctionEnd;
	out[3] = S.bound;
	return (int)n;
}
