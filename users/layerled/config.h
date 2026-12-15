#pragma once

/* The lighting runtime carries key and layer state in its own split RPC; the
 * screens module, when enabled, syncs its settings and images in another. */
#ifdef LAYERLED_SCREENS_ENABLE
#    define SPLIT_TRANSACTION_IDS_USER LAYER_LIGHTING_SYNC, LAYERLED_SCREENS_SYNC
#    define LAYERLED_SCREENS_EEPROM_RESERVE 256
#else
#    define SPLIT_TRANSACTION_IDS_USER LAYER_LIGHTING_SYNC
#    define LAYERLED_SCREENS_EEPROM_RESERVE 0
#endif

/* Reserve the final 512 bytes of emulated EEPROM for the RGB profile and,
 * before it, the screen settings.  Vial's dynamic keymap and macros occupy
 * the preceding range. */
#define LAYER_LIGHTING_EEPROM_RESERVE 512
#define LAYER_LIGHTING_EEPROM_ADDR (TOTAL_EEPROM_BYTE_COUNT - LAYER_LIGHTING_EEPROM_RESERVE)
#define LAYERLED_SCREENS_EEPROM_ADDR (LAYER_LIGHTING_EEPROM_ADDR - LAYERLED_SCREENS_EEPROM_RESERVE)
#define DYNAMIC_KEYMAP_EEPROM_MAX_ADDR (LAYERLED_SCREENS_EEPROM_ADDR - 1)
