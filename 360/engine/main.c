// Giga Wing Generations 360 engine, step 1: boots, reads the PE header of the player's own game.exe from game:\ (the
// GOD package's disc), logs what it finds, then clears the screen every frame until Back is pressed.
// The translated game code and the platform layer get linked in here later (dev_notes/dev_notes.md, "Xbox 360 port").

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "settings.h"
#include "xsdk/gpu.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/present.h"
#include "xsdk/splash.h"
#include "xsdk/texture.h"
#include "xsdk/thread.h"

enum {
	SPLASH_MS = 2000,
	BUFFERS = 2,
	SWAP_INTERVAL = 1,
	// The Guide's first opening held a frame up 2.7 s (xsdk:docs/HARDWARE.md, "The Guide, milestone 37").
	BEGIN_TIMEOUT_MS = 5000,
	FENCE_TIMEOUT_MS = 1000,
	CLEAR_ARGB = 0xFF182848,
	MAX_WIDTH = 1280,
};

static void check_first_frame(uint32_t address, uint32_t width, uint32_t height);
static void log_checks(void);
static void check(const char *name, bool passed);

// Direct3D 8 drives the display: the game's Present() lands here (d3d8.c), which resolves the frame and flips.
void gwg_memory_report(const char *tag);
void gwg_d3d8_set_present_hook(void (*hook)(uint32_t clear_argb));
void gwg_d3d8_demo_frame(uint32_t argb);
void gwg_d3d8_gpu_ready(uint32_t w, uint32_t h);
uint32_t gwg_d3d8_open_demo(void);
bool gwg_run_game(uint32_t entry, uint32_t seconds);

static uint32_t frame_address, frame_width, frame_height, frame_index;
static bool frame_failed;

static bool begin_frame(void)
{
	const NTSTATUS status = xsdk_present_begin(&frame_address, BEGIN_TIMEOUT_MS);
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("title: xsdk_present_begin failed: 0x%08X", (unsigned)status);
		frame_failed = true;
	}
	return !frame_failed;
}

static volatile bool game_owns_display;       // set by the game's first Present
static volatile bool game_starting;           // set before the game thread starts: its clear colour and the engine's share one eDRAM
static void d3d_present(uint32_t clear_argb)
{
	// The resolve copies eDRAM into the front buffer, then clears eDRAM for the next frame.
	xsdk_gpu_resolve(frame_address, frame_width, frame_height, clear_argb);
	// Frame 0 copies whatever eDRAM held; frame 1, the first clear (unless the game is already drawing its own picture).
	if (frame_index == 1 && !game_owns_display && !game_starting)      // the check is for the engine's own frames, not the game's
		check_first_frame(frame_address, frame_width, frame_height);
	xsdk_present_end();
	frame_index++;
	begin_frame();
}

// The game's Present: from its first call the game owns the display and this thread stops presenting.
static void game_present(uint32_t clear_argb)
{
	game_owns_display = true;
	{ static uint32_t frames; if (++frames % 600 == 1) gwg_memory_report("game"); }          // every ~10 s, the first 60 reports
	d3d_present(clear_argb);
}

static void menu_frame_end(void) { d3d_present(CLEAR_ARGB); }

static void run(uint32_t width, uint32_t height)
{
	frame_width = width;
	frame_height = height;
	if (!gwg_d3d8_open_demo()) {
		xsdk_log_write("title: the Direct3D 8 layer has no device");
		return;
	}
	gwg_d3d8_set_present_hook(game_present);
	gwg_d3d8_gpu_ready(width, height);
	if (!begin_frame())
		return;
	// With the translated game in the code slot the game drives the display (its Present lands in d3d_present, on its thread);
	// this thread only keeps the display fed. Without it, the engine shows its own demo frames.
	game_starting = true;
	gwg_settings_load();
	{	// the options menu, unless the player turned it off (holding Back as the title starts brings it back)
		INPUT_STATE pad;
		const bool pad_here = XamInputGetState(0, 0, &pad) == ERROR_SUCCESS;
		if (pad_here && (gwg_cfg.show_menu || (pad.gamepad.buttons & INPUT_GAMEPAD_BACK))) gwg_menu_run(width, height, menu_frame_end);
		else if (!pad_here) xsdk_log_write("title: no pad, starting without the menu");
	}
	const bool game = gwg_run_game(0x5274B6, 0);
	game_starting = game;
	for (;;) {
		if (game) {
			const int64_t iv = -160000; KeDelayExecutionThread(1, 0, &iv);             // 16 ms
			if (!game_owns_display && !frame_failed) d3d_present(CLEAR_ARGB);           // keep the display fed until the game's first Present
			continue;
		}
		INPUT_STATE input = { 0 };
		if (XamInputGetState(0, 0, &input) == ERROR_SUCCESS && input.gamepad.buttons & INPUT_GAMEPAD_BACK)
			break;
		if (frame_failed)
			break;
		// A frame the way the game makes it: BeginScene, Clear, (draws), EndScene, Present, all through the D3D8 stubs.
		gwg_d3d8_demo_frame(CLEAR_ARGB);
	}
}

// The game's image: the PE headers say where it loads and how big it is; the translated code is made for that layout.
static void inspect_game(void)
{
	FILE *file = fopen("game:\\game.exe", "rb");
	if (!file) {
		xsdk_log_write("title: game:\\game.exe not found (the package should carry the player's own copy)");
		return;
	}
	uint8_t head[0x400];
	const size_t got = fread(head, 1, sizeof head, file);
	fclose(file);
	const bool mz = got > 0x40 && head[0] == 'M' && head[1] == 'Z';
	const uint32_t pe = mz ? (uint32_t)head[0x3C] | head[0x3D] << 8 | head[0x3E] << 16 | (uint32_t)head[0x3F] << 24 : 0;
	const bool ok = mz && pe + 0x60 <= got && head[pe] == 'P' && head[pe + 1] == 'E';
	if (ok) {
		const uint8_t *opt = head + pe + 24;
		const uint32_t image_base = opt[28] | opt[29] << 8 | opt[30] << 16 | (uint32_t)opt[31] << 24;
		const uint32_t image_size = opt[56] | opt[57] << 8 | opt[58] << 16 | (uint32_t)opt[59] << 24;
		xsdk_log_write("title: game.exe is a PE image, base %08X, size %08X", (unsigned)image_base, (unsigned)image_size);
	}
	check("title: game:\\game.exe is a PE file", ok);
}


// The translated code: the patcher fills the code slot with PowerPC made from the player's own game.exe;
// vectors.c sets the guest up and, if the development recording gwg_vectors.bin is there, replays it through the code.
int gwg_run_vectors(uint32_t *pass, uint32_t *functions_failed);

static void run_translated_tests(void)
{
	uint32_t pass = 0, functions_failed = 0;
	const int fails = gwg_run_vectors(&pass, &functions_failed);
	if (fails < 0) {
		xsdk_log_write("title: translated-code tests skipped");
		return;
	}
	check("translated code reproduces the original's results on every recorded trial", fails == 0 && pass > 0);
}

int main(void)
{
	xsdk_log_write("title: press Back to end");
	inspect_game();
	run_translated_tests();
	const NTSTATUS splash = xsdk_splash_show(SPLASH_MS);
	if (!NT_SUCCESS(splash))
		xsdk_log_write("title: xsdk_splash_show failed: 0x%08X", (unsigned)splash);
	NTSTATUS status = xsdk_gpu_open();
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("title: xsdk_gpu_open failed: 0x%08X", (unsigned)status);
		return 1;
	}
	uint32_t width = 0;
	uint32_t height = 0;
	status = xsdk_present_open(XSDK_DISPLAY_720P, BUFFERS, SWAP_INTERVAL, &width, &height);
	if (!NT_SUCCESS(status)) {
		// The title's exit gives the GPU back.
		xsdk_log_write("title: xsdk_present_open failed: 0x%08X", (unsigned)status);
		return 1;
	}
	xsdk_log_write("title: the display is %ux%u", (unsigned)width, (unsigned)height);
	run(width, height);
	xsdk_present_close();
	status = xsdk_gpu_close();
	if (!NT_SUCCESS(status))
		xsdk_log_write("title: xsdk_gpu_close failed: 0x%08X", (unsigned)status);
	xsdk_log_write("title: done");
	log_checks();
	return 0;
}

// The checks: what the title can tell of itself from the log, as it can't see the screen.

static uint32_t passed_count;
static uint32_t failed_count;

static void check(const char *name, bool passed)
{
	xsdk_log_write("%s: %s", passed ? "PASS" : "FAIL", name);
	passed_count += passed;
	failed_count += !passed;
}

static void log_checks(void)
{
	xsdk_log_write("checks: %u passed, %u failed", (unsigned)passed_count, (unsigned)failed_count);
}

// Pixel (x, y) of a frame the GPU has resolved, as 0xAARRGGBB. The frame lies in memory as a tiled texture does, so a
// download untiles it, and holds each pixel's bytes B, G, R, then A (xsdk:docs/HARDWARE.md, "A title's buffer on
// screen").
static uint32_t frame_pixel(uint32_t address, uint32_t width, uint32_t height, uint32_t x, uint32_t y)
{
	XsdkTexture frame;
	if (width > MAX_WIDTH || !NT_SUCCESS(xsdk_texture_init(&frame, XSDK_FORMAT_A8R8G8B8, width, height, 1, true)))
		return 0;
	xsdk_texture_attach(&frame, xsdk_present_pixels(address));
	static uint32_t row[MAX_WIDTH];
	xsdk_texture_download_rows(&frame, 0, y, 1, row, sizeof row);
	return __builtin_bswap32(row[x]);
}

// Once the GPU has finished the frame, its middle holds the clear colour.
static void check_first_frame(uint32_t address, uint32_t width, uint32_t height)
{
	const NTSTATUS status = xsdk_gpu_wait(xsdk_gpu_fence(), FENCE_TIMEOUT_MS);
	if (!NT_SUCCESS(status))
		xsdk_log_write("title: xsdk_gpu_wait failed: 0x%08X", (unsigned)status);
	const uint32_t pixel = frame_pixel(address, width, height, width / 2, height / 2);
	if (pixel != CLEAR_ARGB)
		xsdk_log_write("title: the first frame's middle held %08X, not %08X", (unsigned)pixel, (unsigned)CLEAR_ARGB);
	check("title: the first resolved frame holds the clear colour", NT_SUCCESS(status) && pixel == CLEAR_ARGB);
}
