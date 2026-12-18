// The player's options for the Xbox 360 build: which pad button does what, autofire speed, volume. menu.c holds them,
// reads and writes cache:\gwg_settings.ini and shows the pre-game menu; dxsup.c's JVS board and mixer read them.
#ifndef GWG_SETTINGS_H
#define GWG_SETTINGS_H

#include <stdbool.h>
#include <stdint.h>

#include "xsdk/kernel.h"

// the game's controls, in the order of the menu (the same names as the PC shim's ini)
enum { BTN_SHOT, BTN_BOMB, BTN_RAPID, BTN_START, BTN_COIN, BTN_SERVICE, BTN_TEST, BTN_COUNT };

// pad buttons a control can be given (PAD_NONE = unused)
enum { PAD_NONE, PAD_A, PAD_B, PAD_X, PAD_Y, PAD_LB, PAD_RB, PAD_LT, PAD_RT, PAD_BACK, PAD_START, PAD_LS, PAD_RS, PAD_COUNT };

typedef struct {
	uint8_t map[BTN_COUNT];     // the pad button (PAD_*) for each control; player 2 is the second pad with the same map
	uint8_t autofire_rate;      // shots a second while the rapid-fire control is held, 1 to 30
	uint8_t volume;             // master volume, 0 to 100
	uint8_t rotation;           // 0 = the picture as the game draws it (for a monitor turned on its side), 1 or 2 = turned a quarter turn in the engine
} gwg_settings_t;

extern gwg_settings_t gwg_cfg;

void gwg_settings_defaults(void);
void gwg_settings_load(void);
void gwg_settings_save(void);
bool gwg_pad_down(const INPUT_STATE *st, unsigned pad_button);
// Shows the menu and returns when the player starts the game; frame_end resolves, flips and begins the next frame.
void gwg_menu_run(uint32_t width, uint32_t height, void (*frame_end)(void));

#endif
