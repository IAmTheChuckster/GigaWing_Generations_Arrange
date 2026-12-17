// Direct3D 8 shader bytecode (vs_1_1, ps_1_1) to SPIR-V; see d3dshader.c.
#ifndef GWG_D3DSHADER_H
#define GWG_D3DSHADER_H
#include <stdint.h>

typedef struct {
	// A vertex shader: bit n set when input register vn is read; outputs bits 0, 1 = oD0, oD1, 2..5 = oT0..oT3, 8 = oPos.
	// A pixel shader: inputs bits 0, 1 = v0, v1, 2..5 = t0..t3 (as locations).
	uint32_t inputs, outputs;
	uint32_t samplers;          // bit n: texture stage n is sampled
	const char *error;          // set when the translation fails
} d3dsh_info;

enum { D3DSH_MAX_WORDS = 16384 };

// Translates the token stream. Returns the SPIR-V word count, or -1 with info->error set.
int d3dsh_translate(const uint32_t *tokens, uint32_t count, int pixel, uint32_t *out, uint32_t out_words, d3dsh_info *info);
#endif
