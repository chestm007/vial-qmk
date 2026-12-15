#pragma once

/* The lighting runtime carries key and layer state in its own split RPC. */
#define SPLIT_TRANSACTION_IDS_USER LAYER_LIGHTING_SYNC

/* Reserve the final 512 bytes of emulated EEPROM for the RGB profile.
 * Vial's dynamic keymap and macros occupy the preceding range. */
#define LAYER_LIGHTING_EEPROM_RESERVE 512
#define DYNAMIC_KEYMAP_EEPROM_MAX_ADDR (TOTAL_EEPROM_BYTE_COUNT - LAYER_LIGHTING_EEPROM_RESERVE - 1)
#define LAYER_LIGHTING_EEPROM_ADDR (DYNAMIC_KEYMAP_EEPROM_MAX_ADDR + 1)
