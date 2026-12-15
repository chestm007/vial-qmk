#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "dynamic_keymap.h"

/* Vial custom command 0x0e, protocol version 1.  Palette selector zero is
 * deliberately reserved for inherited/pass-through lighting. */
#define LAYER_LIGHTING_PROTOCOL_VERSION 1
#define LAYER_LIGHTING_STATE_COUNT 3
#define LAYER_LIGHTING_PALETTE_COUNT 15

#ifndef LAYER_LIGHTING_LAYER_COUNT
#    define LAYER_LIGHTING_LAYER_COUNT DYNAMIC_KEYMAP_LAYER_COUNT
#endif

/* Number of RGB matrix LEDs that sit under a switch, i.e. LEDs referenced by
 * the matrix.  Each keymap states it so the profile size is fixed at build
 * time; it is checked against the board's LED map at start-up. */
#ifndef LAYER_LIGHTING_KEY_COUNT
#    error "Define LAYER_LIGHTING_KEY_COUNT in the keymap's config.h"
#endif

enum layer_lighting_state {
    LAYER_LIGHTING_UP,
    LAYER_LIGHTING_DOWN,
    LAYER_LIGHTING_HELD,
};

void layer_lighting_init(void);
void layer_lighting_task(void);
/* Runs on both halves; stores a profile committed from the other half. */
void layer_lighting_housekeeping(void);
void layer_lighting_key_event(uint8_t row, uint8_t col, bool pressed);
void layer_lighting_layer_changed(void);
bool layer_lighting_rgb_indicators(void);
void layer_lighting_vial_command(uint8_t *data, uint8_t length);
