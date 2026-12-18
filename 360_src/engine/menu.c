// The options the player sets before the game: the pad button for each of the game's controls (the same list the PC shim's
// ini has), autofire speed and volume. They live in cache:\gwg_settings.ini; the menu is drawn with xsdk's text and run by
// the pad before the game starts.

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "settings.h"
#include "xsdk/gpu.h"
#include "xsdk/log.h"
#include "xsdk/text.h"

gwg_settings_t gwg_cfg;

#define SETTINGS_PATH "cache:\\gwg_settings.ini"

static const char *const pad_name[PAD_COUNT] = { "none", "A", "B", "X", "Y", "LB", "RB", "LT", "RT", "BACK", "START", "LS", "RS" };
static const char *const control_key[BTN_COUNT] = { "Shot", "Bomb", "RapidFire", "Start", "Coin", "Service", "Test" };
static const char *const control_label[BTN_COUNT] = { "Shot", "Bomb", "Rapid fire", "Start", "Coin", "Service", "Test" };

void gwg_settings_defaults(void)
{
	static const uint8_t d[BTN_COUNT] = { PAD_A, PAD_B, PAD_X, PAD_START, PAD_BACK, PAD_LB, PAD_RB };
	memcpy(gwg_cfg.map, d, sizeof d);
	gwg_cfg.autofire_rate = 15;
	gwg_cfg.volume = 100;
	gwg_cfg.rotation = 0;
}

// A pad button's name, as in the ini (A B X Y LB RB LT RT BACK START LS RS, or empty), to its number; -1 for an unknown name.
static int pad_from_name(const char *s)
{
	if (!*s) return PAD_NONE;
	for (int i = 0; i < PAD_COUNT; i++) {
		const char *n = pad_name[i];
		size_t k = 0;
		while (n[k] && s[k] && toupper((unsigned char)n[k]) == toupper((unsigned char)s[k])) k++;
		if (!n[k] && !s[k]) return i;
	}
	return -1;
}

void gwg_settings_load(void)
{
	gwg_settings_defaults();
	FILE *f = fopen(SETTINGS_PATH, "r");
	if (!f) return;
	char line[96];
	while (fgets(line, sizeof line, f)) {
		if (line[0] == ';' || line[0] == '[') continue;
		char *eq = strchr(line, '=');
		if (!eq) continue;
		*eq = 0;
		char *key = line, *val = eq + 1;
		while (*key == ' ') key++;
		for (char *e = key + strlen(key); e > key && (e[-1] == ' ' || e[-1] == '\t'); ) *--e = 0;
		while (*val == ' ') val++;
		for (char *e = val + strlen(val); e > val && (e[-1] == ' ' || e[-1] == '\r' || e[-1] == '\n' || e[-1] == '\t'); ) *--e = 0;
		for (int i = 0; i < BTN_COUNT; i++) {
			if (strcasecmp(key, control_key[i])) continue;
			const int p = pad_from_name(val);
			if (p >= 0) gwg_cfg.map[i] = (uint8_t)p;
		}
		if (!strcasecmp(key, "AutofireRate")) { const int v = atoi(val); gwg_cfg.autofire_rate = (uint8_t)(v < 1 ? 1 : v > 30 ? 30 : v); }
		else if (!strcasecmp(key, "Rotation")) { const int v = atoi(val); gwg_cfg.rotation = v == 90 ? 1 : v == 270 ? 2 : 0; }
		else if (!strcasecmp(key, "Volume")) { const int v = atoi(val); gwg_cfg.volume = (uint8_t)(v < 0 ? 0 : v > 100 ? 100 : v); }
	}
	fclose(f);
}

void gwg_settings_save(void)
{
	FILE *f = fopen(SETTINGS_PATH, "w");
	if (!f) { xsdk_log_write("menu: could not write %s", SETTINGS_PATH); return; }
	fprintf(f, "; Giga Wing Generations for the Xbox 360: the options menu writes this file.\n");
	fprintf(f, "; Values: A B X Y LB RB LT RT BACK START LS RS (empty = unused). Player 2 is the second pad with the same buttons.\n");
	for (int i = 0; i < BTN_COUNT; i++) fprintf(f, "%s=%s\n", control_key[i], gwg_cfg.map[i] ? pad_name[gwg_cfg.map[i]] : "");
	fprintf(f, "; RapidFire (autofire): holding it taps Shot. Shot and Bomb take priority over it.\n");
	fprintf(f, "; AutofireRate = shots per second (1-30)\nAutofireRate=%u\n", (unsigned)gwg_cfg.autofire_rate);
	fprintf(f, "; Volume = master volume, 0-100\nVolume=%u\n", (unsigned)gwg_cfg.volume);
	fprintf(f, "; Rotation = 0, 90 or 270: turns the picture in the engine for a monitor that is not turned on its side\nRotation=%u\n", gwg_cfg.rotation == 1 ? 90u : gwg_cfg.rotation == 2 ? 270u : 0u);
	fclose(f);
}

bool gwg_pad_down(const INPUT_STATE *st, unsigned code)
{
	static const uint16_t mask[PAD_COUNT] = { 0, INPUT_GAMEPAD_A, INPUT_GAMEPAD_B, INPUT_GAMEPAD_X, INPUT_GAMEPAD_Y,
		INPUT_GAMEPAD_LEFT_SHOULDER, INPUT_GAMEPAD_RIGHT_SHOULDER, 0, 0, INPUT_GAMEPAD_BACK, INPUT_GAMEPAD_START,
		INPUT_GAMEPAD_LEFT_THUMB, INPUT_GAMEPAD_RIGHT_THUMB };
	if (code == PAD_LT) return st->gamepad.left_trigger > 100;
	if (code == PAD_RT) return st->gamepad.right_trigger > 100;
	return code < PAD_COUNT && mask[code] && (st->gamepad.buttons & mask[code]);
}

// ---- the menu ---------------------------------------------------------------------------------------------------------
// Two screens: the main one (Start Game, Options) and Options. In Options a control's row takes the next pad button pressed as its
// button (left and right step through the list instead, which also reaches "none"); the rest is saved only by the Save row.

enum { MAIN_START, MAIN_OPTIONS, MAIN_ROWS };
enum { ROW_CONTROL0, ROW_AUTOFIRE = ROW_CONTROL0 + BTN_COUNT, ROW_VOLUME, ROW_ROTATION, ROW_DEFAULTS, ROW_SAVE, ROW_BACK, ROWS };
enum { K_UP = 1, K_DOWN = 2, K_LEFT = 4, K_RIGHT = 8, K_A = 16, K_B = 32, K_START = 64 };

static unsigned pad_keys(const INPUT_STATE *st)
{
	const uint16_t b = st->gamepad.buttons;
	const int lx = st->gamepad.thumb_lx, ly = st->gamepad.thumb_ly;
	unsigned k = 0;
	if ((b & INPUT_GAMEPAD_DPAD_UP) || ly > 16000) k |= K_UP;
	if ((b & INPUT_GAMEPAD_DPAD_DOWN) || ly < -16000) k |= K_DOWN;
	if ((b & INPUT_GAMEPAD_DPAD_LEFT) || lx < -16000) k |= K_LEFT;
	if ((b & INPUT_GAMEPAD_DPAD_RIGHT) || lx > 16000) k |= K_RIGHT;
	if (b & INPUT_GAMEPAD_A) k |= K_A;
	if (b & INPUT_GAMEPAD_B) k |= K_B;
	if (b & INPUT_GAMEPAD_START) k |= K_START;
	return k;
}

// the pad buttons held now, one bit per PAD_* number
static unsigned pad_codes(const INPUT_STATE *st)
{
	unsigned m = 0;
	for (unsigned c = PAD_A; c < PAD_COUNT; c++) if (gwg_pad_down(st, c)) m |= 1u << c;
	return m;
}

static void change(int row, int dir)
{
	if (row >= ROW_CONTROL0 && row < ROW_CONTROL0 + BTN_COUNT) {
		uint8_t *m = &gwg_cfg.map[row - ROW_CONTROL0];
		*m = (uint8_t)((*m + PAD_COUNT + dir) % PAD_COUNT);
	} else if (row == ROW_AUTOFIRE) {
		const int v = gwg_cfg.autofire_rate + dir;
		gwg_cfg.autofire_rate = (uint8_t)(v < 1 ? 1 : v > 30 ? 30 : v);
	} else if (row == ROW_ROTATION) {
		gwg_cfg.rotation = (uint8_t)((gwg_cfg.rotation + 3 + dir) % 3);
	} else if (row == ROW_VOLUME) {
		const int v = gwg_cfg.volume + 10 * dir;
		gwg_cfg.volume = (uint8_t)(v < 0 ? 0 : v > 100 ? 100 : v);
	}
}

static void option_text(int row, char *out, size_t n)
{
	if (row >= ROW_CONTROL0 && row < ROW_CONTROL0 + BTN_COUNT) {
		const uint8_t p = gwg_cfg.map[row - ROW_CONTROL0];
		snprintf(out, n, "%-14s< %-5s >", control_label[row - ROW_CONTROL0], pad_name[p]);
	} else if (row == ROW_AUTOFIRE) snprintf(out, n, "%-14s< %2u/s >", "Autofire rate", (unsigned)gwg_cfg.autofire_rate);
	else if (row == ROW_VOLUME) snprintf(out, n, "%-14s< %3u%% >", "Volume", (unsigned)gwg_cfg.volume);
	else if (row == ROW_ROTATION) snprintf(out, n, "%-14s< %-5s >", "Monitor", gwg_cfg.rotation == 1 ? "90" : gwg_cfg.rotation == 2 ? "270" : "off");
	else if (row == ROW_DEFAULTS) snprintf(out, n, "Reset to defaults");
	else if (row == ROW_SAVE) snprintf(out, n, "Save");
	else snprintf(out, n, "Back");
}

void gwg_menu_run(uint32_t width, uint32_t height, void (*frame_end)(void))
{
	if (!NT_SUCCESS(xsdk_text_open())) { xsdk_log_write("menu: xsdk_text_open failed, starting without the menu"); return; }
	bool in_options = false;
	int main_row = MAIN_START, row = 0;
	unsigned prev = 0, prev_codes = 0, hold[4] = { 0 }, saved_flash = 0;
	gwg_settings_t saved = gwg_cfg;           // what the file holds, to tell when there is something to save
	bool armed = false;                       // buttons held when the menu opens (Back, from the start) must be let go first
	INPUT_STATE st;
	{ const bool ok = XamInputGetState(0, 0, &st) == ERROR_SUCCESS; prev = ok ? pad_keys(&st) : 0; prev_codes = ok ? pad_codes(&st) : 0; }
	for (;;) {
		const bool ok = XamInputGetState(0, 0, &st) == ERROR_SUCCESS;
		const unsigned now = ok ? pad_keys(&st) : 0, codes = ok ? pad_codes(&st) : 0;
		const unsigned new_codes = armed ? codes & ~prev_codes : 0;
		prev_codes = codes;
		if (!now) armed = true;
		unsigned pressed = armed ? now & ~prev : 0;
		for (int d = 0; d < 4; d++) {                     // a held direction repeats after a pause
			const unsigned bit = 1u << d;
			if (!(now & bit)) { hold[d] = 0; continue; }
			hold[d]++;
			if (armed && hold[d] > 24 && (hold[d] - 24) % 5 == 0) pressed |= bit;
		}
		prev = now;
		if (!in_options) {
			if (pressed & K_UP) main_row = (main_row + MAIN_ROWS - 1) % MAIN_ROWS;
			if (pressed & K_DOWN) main_row = (main_row + 1) % MAIN_ROWS;
			if ((pressed & K_START) || ((pressed & K_A) && main_row == MAIN_START)) break;
			if ((pressed & K_A) && main_row == MAIN_OPTIONS) { in_options = true; row = 0; }
		} else {
			if (pressed & K_UP) row = (row + ROWS - 1) % ROWS;
			if (pressed & K_DOWN) row = (row + 1) % ROWS;
			if (pressed & K_LEFT) change(row, -1);
			if (pressed & K_RIGHT) change(row, 1);
			if (row >= ROW_CONTROL0 && row < ROW_CONTROL0 + BTN_COUNT && new_codes) {          // press the button to give this control
				for (unsigned c = PAD_A; c < PAD_COUNT; c++)
					if (new_codes & (1u << c)) { gwg_cfg.map[row - ROW_CONTROL0] = (uint8_t)c; break; }
			} else if (pressed & K_A) {
				if (row == ROW_DEFAULTS) gwg_settings_defaults();
				else if (row == ROW_SAVE) { gwg_settings_save(); saved = gwg_cfg; saved_flash = 120; }
				else if (row == ROW_BACK) in_options = false;
			}
		}

		if (saved_flash) saved_flash--;
		xsdk_gpu_set_target(width, height);
		const int32_t x = (int32_t)width / 2 - 340;
		xsdk_text_draw(x, 40, 3, 0xFFFFFFFF, "GIGA WING GENERATIONS");
		if (!in_options) {
			static const char *const items[MAIN_ROWS] = { "Start Game", "Options" };
			for (int i = 0; i < MAIN_ROWS; i++) {
				char text[48];
				snprintf(text, sizeof text, "%c %s", i == main_row ? '>' : ' ', items[i]);
				xsdk_text_draw(x, 220 + i * 60, 3, i == main_row ? 0xFFFFD040 : 0xFFB8C0D0, text);
			}
			xsdk_text_draw(x, (int32_t)height - 70, 1, 0xFF8090B0, "D-pad/stick: choose   A: select   START: start the game");
		} else {
			xsdk_text_draw(x, 104, 2, 0xFF8090B0, "options");
			for (int i = 0; i < ROWS; i++) {
				char line[64], text[72];
				option_text(i, line, sizeof line);
				snprintf(text, sizeof text, "%c %s", i == row ? '>' : ' ', line);
				xsdk_text_draw(x, 150 + i * 36 + (i >= ROW_DEFAULTS ? 16 : 0), 2, i == row ? 0xFFFFD040 : 0xFFB8C0D0, text);
				if (i == ROW_SAVE && saved_flash) xsdk_text_draw(x + 20 * 8, 150 + i * 36 + 16, 2, 0xFF60D080, "saved");
				else if (i == ROW_SAVE && memcmp(&saved, &gwg_cfg, sizeof saved)) xsdk_text_draw(x + 20 * 8, 150 + i * 36 + 16, 2, 0xFFE08040, "* not saved yet");
			}
			xsdk_text_draw(x, (int32_t)height - 70, 1, 0xFF8090B0, "D-pad/stick: choose   press a pad button to give it to a control   left/right: change a value or clear a control");
		}
		frame_end();
	}
	xsdk_gpu_wait(xsdk_gpu_fence(), 1000);
	xsdk_text_close();
}
