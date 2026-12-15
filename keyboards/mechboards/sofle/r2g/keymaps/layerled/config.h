/* SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#if !defined(KEYBOARD_mechboards_sofle_r2g)
#    error "This layerled keymap supports only mechboards/sofle/r2g"
#endif

#define VIAL_KEYBOARD_UID {0x95, 0xEB, 0xF9, 0x9C, 0x56, 0x05, 0x46, 0x82}

#define VIAL_UNLOCK_COMBO_ROWS {0, 0}
#define VIAL_UNLOCK_COMBO_COLS {0, 1}

/* 60 of the 80 LEDs sit under a switch; the 20 underglow LEDs keep the
 * normal RGB effect. */
#define LAYER_LIGHTING_KEY_COUNT 60

/* keyboard.json's max_brightness (128) is already defined by the generated
 * info_config.h; cap at the level chosen in Vial instead. */
#undef RGB_MATRIX_MAXIMUM_BRIGHTNESS
#define RGB_MATRIX_MAXIMUM_BRIGHTNESS 30

/* The screens module renders landscape rotations on a second surface that
 * shares the stock display buffer. */
#define SURFACE_NUM_DEVICES 2
