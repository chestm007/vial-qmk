#pragma once

#if !defined(KEYBOARD_crkbd_rev4_0_standard) && !defined(KEYBOARD_crkbd_rev4_1_standard)
#    error "The layerled keymap supports only crkbd/rev4_0/standard and crkbd/rev4_1/standard"
#endif

#define VIAL_KEYBOARD_UID {0x89, 0x36, 0x2A, 0xC7, 0xFA, 0xD8, 0x89, 0x45}
#define VIAL_UNLOCK_COMBO_ROWS {0, 0}
#define VIAL_UNLOCK_COMBO_COLS {0, 1}

#undef DYNAMIC_KEYMAP_LAYER_COUNT
#define DYNAMIC_KEYMAP_LAYER_COUNT 6

#define TAPPING_TERM 180

#define MASTER_LEFT

/* All 46 LEDs sit under a switch. */
#define LAYER_LIGHTING_KEY_COUNT 46

// info_config.h (generated from merged info.json) force-includes RGB_MATRIX_MAXIMUM_BRIGHTNESS
// = 120 (inherited from the legacy root crkbd/info.json) before this file; this board's real max
// is 50 (matches the live firmware's vialctl clamp), so override it.
#undef RGB_MATRIX_MAXIMUM_BRIGHTNESS
#define RGB_MATRIX_MAXIMUM_BRIGHTNESS 50
