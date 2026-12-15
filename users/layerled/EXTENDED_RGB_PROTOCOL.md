# Extended RGB vendor protocol

The `layerled` keymaps expose their per-key lighting profile through Vial's raw
HID interface. They use the otherwise unassigned Vial command `0xFE, 0x0E` and
do not alter the Vial v6 protocol or the keyboard UID.

All requests and replies are 32 bytes. Request byte 2 is the operation. Reply
byte 0 is the status: `0` success, `1` locked, `2` invalid request. Writes
require the usual Vial unlock procedure.

| Op | Request payload | Successful reply |
|---|---|---|
| 0 | — | protocol, layer count, key count, states (3), palette count (15), packed-selector length |
| 1 | byte 3: palette index 0–14 | index and RGB bytes |
| 2 | byte 3: palette index; bytes 4–6: RGB | status |
| 3 | bytes 3–4: selector-byte offset LE; byte 5: count (max 26) | count then packed bytes |
| 4 | bytes 3–4: selector-byte offset LE; byte 5: count; bytes 6…: packed bytes | status |
| 5 | — | enabled flag and held delay in milliseconds LE |
| 6 | byte 4: enabled flag; bytes 5–6: held delay LE (50–5000 ms) | status |
| 7 | — | commit the in-RAM profile to EEPROM on both halves |
| 8 | — | reset the in-RAM profile to defaults; follow with op 7 to persist |
| 9 | — | read-only runtime diagnostics: effective layer, local/remote layer state, pressed and held masks |
| 10 | byte 3: key slot; byte 4: state | read-only effective selector and active layer for that physical key/state |

Layer and key counts depend on the board; read them with op 0.

| Board | Layers | Key slots | Other LEDs |
|---|---|---|---|
| `crkbd/rev4_0/standard`, `crkbd/rev4_1/standard` | 6 | 46 | none |
| `mechboards/sofle/r2g` | 4 | 60 | 20 underglow, left on the normal RGB effect |

Selectors are four-bit values, two cells per byte, low nibble first. Their
linear cell order is `((layer * key-count + key-slot) * 3 + state)`. States are
`up=0`, `down=1`, `held=2`; selector `0` means inherit from the next lower
active layer for that same physical switch/state; selectors `1..15` choose
palette entries `0..14`.

Key slots number the LEDs that sit under a switch (those referenced by the
matrix in the keyboard's `rgb_matrix.layout`), in ascending LED-index order.
On boards where every LED is under a switch, such as the Corne, the key slot
equals the LED index. Slots follow physical switches, not configured keycodes.
The firmware synchronizes both the profile and pressed/held state to the other
half over QMK split RPC.

## Keymap requirements

The shared code lives in `users/layerled/` and is picked up automatically by
any keymap named `layerled`. Such a keymap must define
`LAYER_LIGHTING_KEY_COUNT` (its number of key slots) in `config.h`; the
firmware checks it against the LED map at start-up and leaves the normal RGB
effect in charge if it does not match. The layer count defaults to
`DYNAMIC_KEYMAP_LAYER_COUNT`. The profile occupies the final 512 bytes of
EEPROM, which `users/layerled/config.h` reserves by lowering
`DYNAMIC_KEYMAP_EEPROM_MAX_ADDR`.

Keymaps on boards with the Mechboards LCD can also set `LAYERLED_SCREENS = yes`
in `rules.mk` for configurable screens; see [SCREENS_PROTOCOL.md](SCREENS_PROTOCOL.md).
