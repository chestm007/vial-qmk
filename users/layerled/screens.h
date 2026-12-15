/* SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "dynamic_keymap.h"

/* Live-configurable LCD layouts, edited through the Vial custom command
 * 0x0e with operations 0x20-0x2f; see SCREENS_PROTOCOL.md. */
#define SCREENS_PROTOCOL_VERSION 1
#define SCREENS_OP_FIRST 0x20
#define SCREENS_OP_LAST 0x2f

#define SCREENS_HALF_COUNT 2
#define SCREENS_SLOT_COUNT 8
#define SCREENS_TEXT_LINES 4
#define SCREENS_TEXT_LENGTH 21 /* 20 characters and the terminator */
#define SCREENS_LAYER_NAME_LENGTH 11 /* 10 characters and the terminator */
#define SCREENS_MAX_SPLASH_SECONDS 30
#define SCREENS_IMAGE_PIXELS_PER_PACKET 12

#ifndef SCREENS_LAYER_NAMES
#    define SCREENS_LAYER_NAMES DYNAMIC_KEYMAP_LAYER_COUNT
#endif

enum screens_widget {
    SCREENS_WIDGET_NONE,
    SCREENS_WIDGET_LAYER_BOXES,
    SCREENS_WIDGET_LAYER_NAME,
    SCREENS_WIDGET_WPM_TEXT,
    SCREENS_WIDGET_WPM_CHART,
    SCREENS_WIDGET_LOCKS,
    SCREENS_WIDGET_OS,
    SCREENS_WIDGET_RGB_MODE,
    SCREENS_WIDGET_RGB_BARS,
    SCREENS_WIDGET_BACKLIGHT,
    SCREENS_WIDGET_TEXT,
    SCREENS_WIDGET_SPACER,
    SCREENS_WIDGET_COUNT,
};

enum screens_flag {
    SCREENS_FLAG_ACCENT_FOLLOWS_RGB = 1 << 0,
};

typedef struct __attribute__((packed)) {
    uint8_t rotation; /* painter_rotation_t: 0, 90, 180 or 270 degrees */
    uint8_t widgets[SCREENS_SLOT_COUNT];
} screens_half_t;

/* The settings block is exchanged byte for byte with the host and the other
 * half, so its layout is part of the protocol. */
typedef struct __attribute__((packed)) {
    uint8_t        splash_seconds;
    uint8_t        flags;
    uint8_t        accent_hue;
    uint8_t        accent_sat;
    uint8_t        accent_val;
    screens_half_t half[SCREENS_HALF_COUNT];
    char           text[SCREENS_TEXT_LINES][SCREENS_TEXT_LENGTH];
    char           layer_names[SCREENS_LAYER_NAMES][SCREENS_LAYER_NAME_LENGTH];
} screens_settings_t;

/* Called from the keymap hooks in layerled.c. */
void screens_post_init(void);
void screens_task(void);
void screens_vial_command(uint8_t *data, uint8_t length);
