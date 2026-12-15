# Screens vendor protocol

Keymaps built with `LAYERLED_SCREENS = yes` (currently
`mechboards/sofle/r2g:layerled`) replace the stock Mechboards LCD UI with
configurable layouts. They share the Vial custom command `0xFE, 0x0E` with the
[Extended RGB protocol](EXTENDED_RGB_PROTOCOL.md) and use operations
`0x20`–`0x2F`.

All requests and replies are 32 bytes. Request byte 2 is the operation. Reply
byte 0 is the status:

| Status | Meaning |
|---|---|
| 0 | success |
| 1 | locked: every operation except `0x20`, `0x21` and `0x28` needs the Vial unlock |
| 2 | invalid request |
| 3 | the other half is not connected, or is busy; retry the request |

The USB half answers the host and forwards settings and images to the other
half over a split RPC. Settings are applied immediately on both halves and
only kept across power cycles after `0x23`.

## Operations

| Op | Request payload | Successful reply |
|---|---|---|
| `0x20` | — | capabilities, below |
| `0x21` | bytes 3–4: settings offset LE; byte 5: count (max 26) | byte 1: count; bytes 2…: settings bytes |
| `0x22` | bytes 3–4: settings offset LE; byte 5: count (max 26); bytes 6…: settings bytes | status |
| `0x23` | — | save the settings to EEPROM on both halves, and each half's image to its flash |
| `0x24` | — | reset the settings to defaults; follow with `0x23` to persist |
| `0x25` | byte 3: half; bytes 4–11: x, y, width, height, each u16 LE | start an image on that half |
| `0x26` | byte 3: half; bytes 4–5: pixel offset LE; byte 6: pixel count (1–12); bytes 7…: pixels | status |
| `0x27` | byte 3: half | remove the image, and any saved image, and show the widgets again |
| `0x28` | — | read-only diagnostics, below |

Halves are `0` left and `1` right, whichever half has USB.

### Capabilities (`0x20`)

| Byte | Value |
|---|---|
| 1 | protocol version, `1` |
| 2 | widget ID count, including `0` (none) |
| 3 | widget slots per half |
| 4 | custom text lines |
| 5 | bytes per text line, including the terminator |
| 6 | layer names |
| 7 | bytes per layer name, including the terminator |
| 8–9 | panel width in portrait, LE (135) |
| 10–11 | panel height in portrait, LE (240) |
| 12–13 | settings block size, LE |
| 14 | maximum pixels per image packet |
| 15 | the half answering (the USB half) |
| 16 | `1` if the other half is connected |
| 17 | `1` if the USB half is showing an image |
| 18… | pixel height of widgets `1` … count−1, including the gap after each |
| then | top margin, then the gap between widgets |

The text widget's entry is the height of one line: the widget is
`lines × entry + gap` tall, where `lines` runs to the last non-empty line, and
takes no space when every line is empty.

### Diagnostics (`0x28`)

The USB half pings the other half and reports both halves' sync state.

| Byte | Value |
|---|---|
| 1 | `1` if the other half is connected |
| 2 | `1` if the ping RPC succeeded |
| 3 | the other half's status for the ping |
| 4–5 | its image queue head and tail |
| 6 | `1` if it has received settings it has not applied yet |
| 7 | `1` once its display is initialised |
| 8 | `1` if it is showing an image |
| 9–10 | its configured and applied rotation |
| 11 | `1` if a Save is still being sent to it |
| 12 | `1` if a live settings update is still being sent to it |
| 13–14 | bytes of that update sent so far, LE |

When the ping fails, byte 3 is `0xFF` and bytes 4–10 are `0`.

## Settings block

The block is exchanged byte for byte. With the Sofle's four layer names it is
151 bytes:

| Offset | Size | Field |
|---|---|---|
| 0 | 1 | splash duration in seconds at power-on, `0` off, at most 30 |
| 1 | 1 | flags: bit 0, the accent colour follows the RGB hue and saturation |
| 2 | 3 | fixed accent colour: hue, saturation, value |
| 5 | 1 | left rotation: `0` 0°, `1` 90°, `2` 180°, `3` 270° |
| 6 | 8 | left widget IDs, top to bottom; `0` is an empty slot |
| 14 | 1 | right rotation |
| 15 | 8 | right widget IDs |
| 23 | 4 × 21 | custom text lines, NUL-terminated |
| 107 | n × 11 | layer names, NUL-terminated |

Widgets stack from the top of the screen in slot order. A widget that does not
fit, and every slot after it, is left out. Rotations 90° and 270° give a
240 × 135 landscape screen.

| ID | Widget |
|---|---|
| 1 | layer numbers, with the active layer highlighted |
| 2 | active layer name |
| 3 | words per minute |
| 4 | words-per-minute chart |
| 5 | Caps, Num and Scroll Lock |
| 6 | detected host OS |
| 7 | RGB effect name |
| 8 | RGB hue, saturation and value bars |
| 9 | LCD backlight bar |
| 10 | custom text |
| 11 | 12-pixel spacer |

The defaults match the stock Mechboards layout: layers, WPM, chart, locks and
OS on the left, and RGB effect, RGB bars and backlight on the right.

The settings use 256 bytes of EEPROM immediately before the Extended RGB
profile, taken from the end of Vial's macro space.

## Images

`0x25` clears the half's screen to black and opens a window; `0x26` fills it
left to right, top to bottom. Pixels are RGB565, two bytes each, high byte
first. The offset must equal the number of pixels already sent. Resending the
last chunk after a lost reply is acknowledged without writing it twice; any
other offset is rejected. The window must fit the half's orientation, including
a rotation set just before.

The image stays until `0x27` or a rotation change.

`0x23` also saves the image each half is showing to that half's flash, just
below the EEPROM area, and the half shows it at power-on instead of the
widgets if its rotation is unchanged. Saving while a half shows widgets
removes that half's saved image, as does `0x27`. The image occupies one
aligned 64 KiB flash block, written in the background after Save. Erasing it
pauses the keyboard once for roughly 150 ms, felt on both halves because the
split link stalls too. Changing the image before the save completes abandons
it, and the previously saved image is removed rather than kept. Saved images
survive firmware updates.
