// Direct3D 8 shader bytecode (vs_1_1, ps_1_1) to SPIR-V; see d3dshader.c.
#ifndef GWG_D3DSHADER_H
#define GWG_D3DSHADER_H
#include <stdint.h>

typedef struct {
	// A vertex shader: bit n set when input register vn is read; outputs bits 0, 1 = oD0, oD1, 2..5 = oT0..oT3, 8 = oPos.
	// A pixel shader: inputs bits 0, 1 = v0, v1, 2..5 = t0..t3 (as locations).
	uint32_t inputs, outputs;
	uint32_t declared;          // vertex shaders, set before translating: bit n set when the declaration provides vn (0: all); other inputs read as zero
	uint8_t ncomp[16];          // vertex shaders, set before translating: how many floats the declaration gives vn (1..4); the rest read as 0, 0, 0, 1
	uint32_t samplers;          // bit n: texture stage n is sampled
	const char *error;          // set when the translation fails
} d3dsh_info;

enum { D3DSH_MAX_WORDS = 16384 };

// Translates the token stream. For a vertex shader alpha_func is 0, or 1 or 2 to turn the position a quarter turn (see d3dshader.c).
// alpha_func (pixel shaders only) is a D3DCMP value 1..7 for an alpha test that kills the pixel
// when alpha FUNC ref fails, ref being c8.x; 0 or 8 for none. Returns the SPIR-V word count, or -1 with info->error set.
int d3dsh_translate(const uint32_t *tokens, uint32_t count, int pixel, int alpha_func, uint32_t *out, uint32_t out_words, d3dsh_info *info);
#endif
