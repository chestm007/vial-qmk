/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "screens.h"

#include <ctype.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "quantum.h"
#include "eeprom.h"
#include "split_util.h"
#include "transactions.h"
#include "transport.h"
#include "vial.h"
#include "version.h"
#include "lib/lib8tion/lib8tion.h"
#include "backlight/backlight.h"
#include "common/display_lcd.h"
#include "painter/generic/qp_surface_internal.h"
#include "qp_comms.h"
#include "qp_st77xx_opcodes.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "wear_leveling_rp2040_flash_config.h"

/* Defined by the Mechboards display code. */
const char *rgb_matrix_get_mode_name(uint8_t mode);

#define SCREENS_MAGIC 0x4c4c5331UL /* "LLS1" */
#define SCREENS_STORAGE_VERSION 1

#define PANEL_WIDTH 135
#define PANEL_HEIGHT 240
#define TICK_MS 100
#define TOP_MARGIN 4
#define GAP 6
#define SPACER_HEIGHT 12
#define CHART_HEIGHT 70
#define CHART_MAX_WIDTH PANEL_HEIGHT
#define BAR_LEFT 45

/* Split RPC packets are at most 32 bytes. */
#define SYNC_SETTINGS_CHUNK 27
#define SYNC_QUEUE_LENGTH 32

enum {
    OP_CAPABILITIES = SCREENS_OP_FIRST,
    OP_GET_SETTINGS,
    OP_SET_SETTINGS,
    OP_SAVE,
    OP_RESET,
    OP_IMAGE_BEGIN,
    OP_IMAGE_DATA,
    OP_IMAGE_CLEAR,
    OP_DIAGNOSTICS,
};

enum {
    STATUS_OK,
    STATUS_LOCKED,
    STATUS_INVALID,
    STATUS_UNREACHABLE,
};

enum {
    SYNC_SETTINGS,
    SYNC_IMAGE_BEGIN,
    SYNC_IMAGE_DATA,
    SYNC_IMAGE_CLEAR,
    SYNC_PING,
};

enum {
    SYNC_FLAG_LAST   = 1 << 0,
    SYNC_FLAG_COMMIT = 1 << 1,
};

typedef struct __attribute__((packed)) {
    uint32_t           magic;
    uint8_t            version;
    screens_settings_t settings;
    uint32_t           checksum;
} screens_storage_t;

typedef struct {
    uint8_t  widget;
    uint16_t top;
    uint16_t height;
    uint32_t signature;
} slot_t;

_Static_assert(sizeof(screens_storage_t) <= LAYERLED_SCREENS_EEPROM_RESERVE, "Screen settings exceed their EEPROM reservation");
_Static_assert(SCREENS_LAYER_NAMES >= 1 && SCREENS_LAYER_NAMES <= 8, "Screens support 1-8 layer names");
_Static_assert(SURFACE_NUM_DEVICES >= 2, "Screens need a second surface for landscape rotations; define SURFACE_NUM_DEVICES 2");
_Static_assert(5 + SYNC_SETTINGS_CHUNK <= RPC_M2S_BUFFER_SIZE, "Settings sync chunk exceeds the split RPC buffer");
_Static_assert(4 + 2 * SCREENS_IMAGE_PIXELS_PER_PACKET <= RPC_M2S_BUFFER_SIZE, "Image chunk exceeds the split RPC buffer");
_Static_assert(7 + 2 * SCREENS_IMAGE_PIXELS_PER_PACKET <= VIAL_RAW_EPSIZE, "Image chunk exceeds the raw HID report");
_Static_assert(18 + SCREENS_WIDGET_COUNT - 1 + 2 <= VIAL_RAW_EPSIZE, "Capabilities reply exceeds the raw HID report");

static const hsv_t BLACK = {0, 0, 0};
static const hsv_t WHITE = {0, 0, 255};
static const hsv_t GREY  = {0, 0, 80};

static screens_settings_t settings;
static screens_storage_t  storage;
static bool               settings_loaded;

static painter_device_t target;
static painter_device_t landscape_surface;
static uint16_t         width = PANEL_WIDTH;
static uint16_t         height = PANEL_HEIGHT;
static uint8_t          applied_rotation;
static bool             display_ready;
static bool             layout_dirty;
static bool             full_flush;
static hsv_t            accent;
static slot_t           slots[SCREENS_SLOT_COUNT];
static uint8_t          slot_count;
static uint8_t          chart_values[CHART_MAX_WIDTH];
static uint16_t         chart_cursor;
static bool             splash_active;
static uint32_t         splash_start;
static bool             image_active;
/* Bumped whenever the shown image changes, so a save in progress notices. */
static uint32_t         image_generation;

static bool saved_image_show(void);

/* Master side of the settings sync.  Save sends a snapshot for the other
 * half to store; edits made while it is in flight only reach the live
 * preview, which is resent afterwards. */
static screens_settings_t saved;
static bool               commit_pending;
static uint16_t           commit_offset;
static bool               sync_pending;
static uint16_t           sync_offset;
static uint32_t           sync_retry_at;
static bool               transport_was_connected;

/* Slave side: written by the split transport thread, consumed by the main
 * loop.  The compiler barrier orders the payload before its ready flag. */
#define BARRIER() __asm__ volatile("" ::: "memory")
static screens_settings_t staging;
static volatile bool      staging_ready;
static volatile bool      staging_commit;
/* Queue position when a Save arrived: packets before it belong to the
 * image being saved. */
static volatile uint8_t   staging_mark;
static bool               image_save_pending;
static uint8_t            image_save_mark;
static uint8_t            queue[SYNC_QUEUE_LENGTH][RPC_M2S_BUFFER_SIZE];
static volatile uint8_t   queue_head;
static volatile uint8_t   queue_tail;

static uint8_t local_half(void) {
    return is_keyboard_left() ? 0 : 1;
}

static uint16_t read_u16(const uint8_t *bytes) {
    return bytes[0] | ((uint16_t)bytes[1] << 8);
}

//----------------------------------------------------------
// Settings

static uint32_t storage_checksum(const screens_storage_t *value) {
    const uint8_t *bytes  = (const uint8_t *)value;
    uint32_t       result = 2166136261UL;
    for (size_t i = 0; i < offsetof(screens_storage_t, checksum); ++i) {
        result ^= bytes[i];
        result *= 16777619UL;
    }
    return result;
}

static void set_widgets(screens_half_t *half, const uint8_t *widgets, uint8_t count) {
    memset(half->widgets, SCREENS_WIDGET_NONE, sizeof(half->widgets));
    memcpy(half->widgets, widgets, count);
}

static void settings_defaults(void) {
    static const uint8_t left[]  = {SCREENS_WIDGET_LAYER_BOXES, SCREENS_WIDGET_WPM_TEXT, SCREENS_WIDGET_WPM_CHART, SCREENS_WIDGET_LOCKS, SCREENS_WIDGET_OS};
    static const uint8_t right[] = {SCREENS_WIDGET_RGB_MODE, SCREENS_WIDGET_RGB_BARS, SCREENS_WIDGET_BACKLIGHT};

    memset(&settings, 0, sizeof(settings));
    settings.splash_seconds = 7;
    settings.flags          = SCREENS_FLAG_ACCENT_FOLLOWS_RGB;
    settings.accent_hue     = 129;
    settings.accent_sat     = 189;
    settings.accent_val     = 255;
    set_widgets(&settings.half[0], left, sizeof(left));
    set_widgets(&settings.half[1], right, sizeof(right));
    for (uint8_t i = 0; i < SCREENS_LAYER_NAMES; ++i) {
        snprintf(settings.layer_names[i], SCREENS_LAYER_NAME_LENGTH, "Layer %u", (unsigned)i + 1);
    }
}

static void settings_load(void) {
    if (settings_loaded) return;
    settings_loaded = true;
    eeprom_read_block(&storage, (const void *)LAYERLED_SCREENS_EEPROM_ADDR, sizeof(storage));
    if (storage.magic == SCREENS_MAGIC && storage.version == SCREENS_STORAGE_VERSION && storage.checksum == storage_checksum(&storage)) {
        settings = storage.settings;
    } else {
        settings_defaults();
    }
}

static void settings_store(void) {
    storage.magic    = SCREENS_MAGIC;
    storage.version  = SCREENS_STORAGE_VERSION;
    storage.settings = settings;
    storage.checksum = storage_checksum(&storage);
    eeprom_update_block(&storage, (void *)LAYERLED_SCREENS_EEPROM_ADDR, sizeof(storage));
}

static void settings_changed(void) {
    layout_dirty = true;
    if (is_keyboard_master()) {
        sync_pending = true;
        sync_offset  = 0;
    }
}

/* Copies a fixed-size field that the host may have left unterminated. */
static void copy_text(char *out, const char *in, size_t size) {
    memcpy(out, in, size);
    out[size - 1] = '\0';
}

static uint8_t text_line_count(void) {
    uint8_t count = 0;
    for (uint8_t i = 0; i < SCREENS_TEXT_LINES; ++i) {
        if (settings.text[i][0] != '\0') count = i + 1;
    }
    return count;
}

//----------------------------------------------------------
// Drawing primitives

static void fill(int32_t left, int32_t top, int32_t right, int32_t bottom, hsv_t color) {
    if (right >= width) right = width - 1;
    if (bottom >= height) bottom = height - 1;
    if (left < 0) left = 0;
    if (top < 0) top = 0;
    if (right < left || bottom < top) return;
    qp_rect(target, left, top, right, bottom, color.h, color.s, color.v, true);
}

/* Centres text in [x, x + span); text wider than the span starts at x and is
 * clipped by the surface. */
static void text(uint16_t x, uint16_t y, uint16_t span, painter_font_handle_t font, const char *str, hsv_t fg, hsv_t bg) {
    int16_t text_width = qp_textwidth(font, str);
    int32_t left       = x + ((int32_t)span - text_width) / 2;
    if (left < x) left = x;
    qp_drawtext_recolor(target, left, y, font, str, fg.h, fg.s, fg.v, bg.h, bg.s, bg.v);
}

static void bar(uint16_t value, uint16_t max_value, uint16_t top, uint16_t bar_height) {
    if (width <= BAR_LEFT + 2 || max_value == 0) return;
    uint16_t length = width - 1 - BAR_LEFT;
    if (value > max_value) value = max_value;
    uint16_t filled = ((uint32_t)length * value) / max_value;
    qp_rect(target, BAR_LEFT, top, BAR_LEFT + length, top + bar_height - 1, accent.h, accent.s, accent.v, false);
    if (filled) qp_rect(target, BAR_LEFT, top, BAR_LEFT + filled, top + bar_height - 1, accent.h, accent.s, accent.v, true);
}

static hsv_t current_accent(void) {
    if (settings.flags & SCREENS_FLAG_ACCENT_FOLLOWS_RGB) {
        return (hsv_t){rgb_matrix_get_hue(), rgb_matrix_get_sat(), 255};
    }
    return (hsv_t){settings.accent_hue, settings.accent_sat, settings.accent_val};
}

static uint8_t current_layer(void) {
    return get_highest_layer(layer_state | default_layer_state);
}

//----------------------------------------------------------
// Widgets

static uint16_t widget_height(uint8_t widget) {
    uint16_t small = pixellari_18->line_height;
    uint16_t large = pixellari_24->line_height;
    switch (widget) {
        case SCREENS_WIDGET_LAYER_BOXES:
            return small + 4 + large + GAP;
        case SCREENS_WIDGET_LAYER_NAME:
            return small + 2 + large + GAP;
        case SCREENS_WIDGET_WPM_TEXT:
            return large + GAP;
        case SCREENS_WIDGET_WPM_CHART:
            return CHART_HEIGHT + GAP;
        case SCREENS_WIDGET_LOCKS:
        case SCREENS_WIDGET_OS:
            return small + GAP;
        case SCREENS_WIDGET_RGB_MODE:
            return large + 4 + 3 * small + GAP;
        case SCREENS_WIDGET_RGB_BARS:
            return 3 * (small + 2) + GAP;
        case SCREENS_WIDGET_BACKLIGHT:
            return large + 4 + small + GAP;
        case SCREENS_WIDGET_TEXT: {
            uint8_t lines = text_line_count();
            return lines ? lines * (small + 2) + GAP : 0;
        }
        case SCREENS_WIDGET_SPACER:
            return SPACER_HEIGHT;
        default:
            return 0;
    }
}

/* The capabilities reply reports this per-line height for the text widget. */
static uint8_t widget_reported_height(uint8_t widget) {
    if (widget == SCREENS_WIDGET_TEXT) return pixellari_18->line_height + 2;
    uint16_t value = widget_height(widget);
    return value > UINT8_MAX ? UINT8_MAX : value;
}

static uint32_t widget_signature(uint8_t widget) {
    switch (widget) {
        case SCREENS_WIDGET_LAYER_BOXES:
        case SCREENS_WIDGET_LAYER_NAME:
            return current_layer();
        case SCREENS_WIDGET_WPM_TEXT:
            return get_current_wpm();
        case SCREENS_WIDGET_LOCKS:
            return host_keyboard_led_state().raw;
        case SCREENS_WIDGET_OS:
            return detected_host_os();
        case SCREENS_WIDGET_RGB_MODE:
            return rgb_matrix_get_mode();
        case SCREENS_WIDGET_RGB_BARS:
            return rgb_matrix_get_hue() | ((uint32_t)rgb_matrix_get_sat() << 8) | ((uint32_t)rgb_matrix_get_val() << 16);
        case SCREENS_WIDGET_BACKLIGHT:
            return get_backlight_level();
        default:
            return 0;
    }
}

static uint16_t chart_width(void) {
    return width < CHART_MAX_WIDTH ? width : CHART_MAX_WIDTH;
}

static void chart_column(const slot_t *slot, uint16_t x) {
    uint16_t base  = slot->top + CHART_HEIGHT - 1;
    uint8_t  value = scale8(CHART_HEIGHT, chart_values[x]);
    qp_line(target, x, slot->top, x, base, 0, 0, 0);
    if (value) qp_line(target, x, base - value + 1, x, base, accent.h, accent.s, accent.v);
}

static const char *os_name(void) {
    switch (detected_host_os()) {
        case OS_MACOS:
            return "MacOS";
        case OS_IOS:
            return "Apple";
        case OS_WINDOWS:
            return "Windows";
        case OS_LINUX:
            return "Linux";
        default:
            return "Unsure";
    }
}

/* Splits an effect name such as SOLID_REACTIVE_MULTIWIDE into up to three
 * title-cased lines, as the stock display does. */
static uint8_t rgb_mode_lines(char *name, char *lines[3]) {
    uint8_t count      = 1;
    bool    capitalise = true;
    lines[0]           = name;
    for (char *p = name; *p; ++p) {
        if (*p == '_') {
            if (count < 3) {
                *p             = '\0';
                lines[count++] = p + 1;
            } else {
                *p = ' ';
            }
            capitalise = true;
        } else {
            *p         = capitalise ? toupper((unsigned char)*p) : tolower((unsigned char)*p);
            capitalise = false;
        }
    }
    return count;
}

static void draw_widget(const slot_t *slot) {
    uint16_t y     = slot->top;
    uint16_t small = pixellari_18->line_height;
    uint16_t large = pixellari_24->line_height;
    char     buffer[48];

    fill(0, y, width - 1, y + slot->height - 1, BLACK);

    switch (slot->widget) {
        case SCREENS_WIDGET_LAYER_BOXES: {
            text(0, y, width, pixellari_18, "LAYER", WHITE, BLACK);
            uint8_t  active    = current_layer();
            uint16_t box_width = width / SCREENS_LAYER_NAMES;
            uint16_t box_top   = y + small + 4;
            for (uint8_t i = 0; i < SCREENS_LAYER_NAMES; ++i) {
                uint16_t x  = i * box_width;
                bool     on = i == active;
                snprintf(buffer, sizeof(buffer), "%u", (unsigned)i + 1);
                if (on) fill(x + 1, box_top, x + box_width - 2, box_top + large - 1, accent);
                text(x, box_top, box_width, pixellari_24, buffer, WHITE, on ? accent : BLACK);
            }
            break;
        }
        case SCREENS_WIDGET_LAYER_NAME: {
            uint8_t active = current_layer();
            text(0, y, width, pixellari_18, "LAYER", WHITE, BLACK);
            if (active < SCREENS_LAYER_NAMES) {
                copy_text(buffer, settings.layer_names[active], SCREENS_LAYER_NAME_LENGTH);
            } else {
                snprintf(buffer, sizeof(buffer), "Layer %u", (unsigned)active + 1);
            }
            text(0, y + small + 2, width, pixellari_24, buffer, accent, BLACK);
            break;
        }
        case SCREENS_WIDGET_WPM_TEXT:
            snprintf(buffer, sizeof(buffer), "WPM:%u", (unsigned)get_current_wpm());
            text(0, y, width, pixellari_24, buffer, WHITE, BLACK);
            break;
        case SCREENS_WIDGET_WPM_CHART:
            for (uint16_t x = 0; x < chart_width(); ++x) {
                chart_column(slot, x);
            }
            break;
        case SCREENS_WIDGET_LOCKS: {
            static const char *const labels[3] = {"CAP", "NUM", "SCR"};
            led_t    leds   = host_keyboard_led_state();
            bool     on[3]  = {leds.caps_lock, leds.num_lock, leds.scroll_lock};
            uint16_t column = width / 3;
            for (uint8_t i = 0; i < 3; ++i) {
                text(i * column, y, column, pixellari_18, labels[i], on[i] ? accent : GREY, BLACK);
            }
            break;
        }
        case SCREENS_WIDGET_OS:
            text(0, y, width, pixellari_18, os_name(), accent, BLACK);
            break;
        case SCREENS_WIDGET_RGB_MODE: {
            char *lines[3] = {NULL, NULL, NULL};
            text(0, y, width, pixellari_24, "RGB", WHITE, BLACK);
            snprintf(buffer, sizeof(buffer), "%s", rgb_matrix_get_mode_name(rgb_matrix_get_mode()));
            uint8_t count = rgb_mode_lines(buffer, lines);
            for (uint8_t i = 0; i < count; ++i) {
                text(0, y + large + 4 + i * small, width, pixellari_18, lines[i], accent, BLACK);
            }
            break;
        }
        case SCREENS_WIDGET_RGB_BARS: {
            static const char *const labels[3] = {"Hue:", "Sat:", "Val:"};
            uint16_t values[3] = {rgb_matrix_get_hue(), rgb_matrix_get_sat(), rgb_matrix_get_val()};
            uint16_t maxima[3] = {UINT8_MAX, UINT8_MAX, RGB_MATRIX_MAXIMUM_BRIGHTNESS};
            for (uint8_t i = 0; i < 3; ++i) {
                uint16_t row = y + i * (small + 2);
                qp_drawtext_recolor(target, 0, row, pixellari_18, labels[i], 0, 0, 255, 0, 0, 0);
                bar(values[i], maxima[i], row + 2, small - 4);
            }
            break;
        }
        case SCREENS_WIDGET_BACKLIGHT:
            text(0, y, width, pixellari_24, "LCD", WHITE, BLACK);
            qp_drawtext_recolor(target, 0, y + large + 4, pixellari_18, "Bri:", 0, 0, 255, 0, 0, 0);
            bar(get_backlight_level(), BACKLIGHT_LEVELS, y + large + 6, small - 4);
            break;
        case SCREENS_WIDGET_TEXT:
            for (uint8_t i = 0; i < SCREENS_TEXT_LINES; ++i) {
                copy_text(buffer, settings.text[i], SCREENS_TEXT_LENGTH);
                if (buffer[0] != '\0') text(0, y + i * (small + 2), width, pixellari_18, buffer, WHITE, BLACK);
            }
            break;
        default:
            break;
    }
}

//----------------------------------------------------------
// Layout and refresh

static void layout(void) {
    const screens_half_t *half = &settings.half[local_half()];
    uint16_t              y    = TOP_MARGIN;
    slot_count                 = 0;
    for (uint8_t i = 0; i < SCREENS_SLOT_COUNT; ++i) {
        uint8_t widget = half->widgets[i];
        if (widget == SCREENS_WIDGET_NONE || widget >= SCREENS_WIDGET_COUNT) continue;
        uint16_t widget_h = widget_height(widget);
        if (widget_h == 0) continue;
        /* The trailing gap may fall off the bottom of the screen. */
        uint16_t needed = widget == SCREENS_WIDGET_SPACER ? widget_h : widget_h - GAP;
        if (y + needed > height) break;
        slots[slot_count++] = (slot_t){.widget = widget, .top = y, .height = widget_h};
        y += widget_h;
    }
}

static void redraw(void) {
    accent = current_accent();
    layout();
    fill(0, 0, width - 1, height - 1, BLACK);
    for (uint8_t i = 0; i < slot_count; ++i) {
        slots[i].signature = widget_signature(slots[i].widget);
        draw_widget(&slots[i]);
    }
    layout_dirty = false;
}

static void draw_splash(void) {
    char    name[] = PRODUCT;
    char   *lines[3];
    uint8_t name_lines = 1;
    lines[0]           = name;
    for (char *p = name; *p && name_lines < 3; ++p) {
        if (*p == ' ') {
            *p                  = '\0';
            lines[name_lines++] = p + 1;
        }
    }
    char date[] = QMK_BUILDDATE;
    date[10]    = '\0';

    uint16_t step   = pixellari_18->line_height + 2;
    bool     titles = height >= PANEL_HEIGHT; /* landscape has room for values only */
    uint16_t rows   = name_lines + 2 + (titles ? 3 : 0);
    uint16_t y      = height > rows * step ? (height - rows * step) / 2 : 0;

    fill(0, 0, width - 1, height - 1, BLACK);
    accent = current_accent();
    if (titles) {
        text(0, y, width, pixellari_18, "PRODUCT", WHITE, BLACK);
        y += step;
    }
    for (uint8_t i = 0; i < name_lines; ++i, y += step) {
        text(0, y, width, pixellari_18, lines[i], accent, BLACK);
    }
    if (titles) {
        text(0, y, width, pixellari_18, "COMPILE DATE", WHITE, BLACK);
        y += step;
    }
    text(0, y, width, pixellari_18, date, accent, BLACK);
    y += step;
    if (titles) {
        text(0, y, width, pixellari_18, "COMMIT", WHITE, BLACK);
        y += step;
    }
    text(0, y, width, pixellari_18, QMK_GIT_HASH, accent, BLACK);
}

static void select_surface(uint8_t rotation) {
    bool landscape   = rotation & 1;
    applied_rotation = rotation;
    target           = landscape ? landscape_surface : surface;
    width            = landscape ? PANEL_HEIGHT : PANEL_WIDTH;
    height           = landscape ? PANEL_WIDTH : PANEL_HEIGHT;
    if (chart_cursor >= chart_width()) chart_cursor = 0;
    qp_init(target, QP_ROTATION_0);
    full_flush   = true;
    layout_dirty = true;
    image_active = false;
    image_generation++;
}

/* Rewrites only the panel's memory access order: qp_init() would reset the
 * panel and block the matrix scan for about 185 ms.  Matches the MADCTL
 * table in qp_st7789_init(). */
static void set_panel_rotation(uint8_t rotation) {
    static const uint8_t madctl[4] = {
        ST77XX_MADCTL_RGB,
        ST77XX_MADCTL_RGB | ST77XX_MADCTL_MX | ST77XX_MADCTL_MV,
        ST77XX_MADCTL_RGB | ST77XX_MADCTL_MX | ST77XX_MADCTL_MY,
        ST77XX_MADCTL_RGB | ST77XX_MADCTL_MV | ST77XX_MADCTL_MY,
    };
    if (qp_comms_start(lcd)) {
        qp_comms_command_databyte(lcd, ST77XX_SET_MADCTL, madctl[rotation]);
        qp_comms_stop(lcd);
    }
    ((painter_driver_t *)lcd)->rotation = rotation;
}

static void apply_rotation(void) {
    uint8_t rotation = settings.half[local_half()].rotation & 3;
    if (rotation == applied_rotation) return;
    set_panel_rotation(rotation);
    select_surface(rotation);
}

static void flush(void) {
    /* Where the 135x240 glass sits in the controller's 240x320 memory. */
    static const struct {
        uint16_t x, y;
    } offsets[4] = {{52, 40}, {40, 53}, {53, 40}, {40, 52}};
    qp_surface_draw(target, lcd, offsets[applied_rotation].x, offsets[applied_rotation].y, full_flush);
    full_flush = false;
}

static uint32_t display_tick(uint32_t trigger_time, void *cb_arg) {
    (void)trigger_time;
    (void)cb_arg;
    apply_rotation();

    chart_values[chart_cursor] = get_current_wpm();
    uint16_t column            = chart_cursor;
    chart_cursor               = (chart_cursor + 1) % chart_width();

    if (image_active) {
        flush();
        return TICK_MS;
    }
    if (splash_active) {
        uint8_t seconds = settings.splash_seconds;
        if (seconds > SCREENS_MAX_SPLASH_SECONDS) seconds = SCREENS_MAX_SPLASH_SECONDS;
        if (timer_elapsed32(splash_start) < (uint32_t)seconds * 1000) {
            flush();
            return TICK_MS;
        }
        splash_active = false;
        if (saved_image_show()) {
            flush();
            return TICK_MS;
        }
        layout_dirty = true;
    }

    hsv_t next = current_accent();
    if (next.h != accent.h || next.s != accent.s || next.v != accent.v) layout_dirty = true;

    if (layout_dirty) {
        redraw();
    } else {
        for (uint8_t i = 0; i < slot_count; ++i) {
            slot_t *slot = &slots[i];
            if (slot->widget == SCREENS_WIDGET_WPM_CHART) {
                chart_column(slot, column);
                continue;
            }
            uint32_t signature = widget_signature(slot->widget);
            if (signature != slot->signature) {
                slot->signature = signature;
                draw_widget(slot);
            }
        }
    }
    flush();
    return TICK_MS;
}

/* Overrides the weak hook in display_lcd.c; the panel is initialised with
 * it before display_init_user() runs. */
painter_rotation_t get_display_rotation(void) {
    settings_load();
    return settings.half[local_half()].rotation & 3;
}

/* Takes over from the stock display: returning false skips its splash, UI
 * and refresh task. */
bool display_init_user(void) {
    settings_load();
    landscape_surface = qp_make_rgb565_surface(PANEL_HEIGHT, PANEL_WIDTH, ((surface_painter_device_t *)surface)->buffer);
    select_surface(settings.half[local_half()].rotation & 3);
    if (settings.splash_seconds) {
        splash_active = true;
        splash_start  = timer_read32();
        draw_splash();
    } else if (!saved_image_show()) {
        redraw();
    }
    flush();
    display_ready = true;
    defer_exec(TICK_MS, display_tick, NULL);
    return false;
}

//----------------------------------------------------------
// Images

static bool window_fits(uint8_t rotation, uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    uint16_t screen_width  = rotation & 1 ? PANEL_HEIGHT : PANEL_WIDTH;
    uint16_t screen_height = rotation & 1 ? PANEL_WIDTH : PANEL_HEIGHT;
    return w != 0 && h != 0 && x < screen_width && y < screen_height && w <= screen_width - x && h <= screen_height - y;
}

/* Tracks an image stream so a chunk resent after a lost reply is
 * acknowledged rather than rejected or written twice. */
typedef struct {
    uint32_t expected;
    uint32_t total;
    uint32_t last_offset;
    uint8_t  last_count;
} image_stream_t;

static image_stream_t local_stream;
static image_stream_t remote_stream; /* owned by the split transport thread */

static void stream_begin(image_stream_t *stream, uint16_t w, uint16_t h) {
    stream->expected    = 0;
    stream->total       = (uint32_t)w * h;
    stream->last_offset = UINT32_MAX;
    stream->last_count  = 0;
}

typedef enum { CHUNK_NEW, CHUNK_REPEAT, CHUNK_INVALID } chunk_kind_t;

static chunk_kind_t stream_check(const image_stream_t *stream, uint16_t offset, uint8_t count) {
    if (count == 0 || count > SCREENS_IMAGE_PIXELS_PER_PACKET) return CHUNK_INVALID;
    if (offset == stream->last_offset && count == stream->last_count && offset + count == stream->expected) return CHUNK_REPEAT;
    if (offset != stream->expected || count > stream->total - offset) return CHUNK_INVALID;
    return CHUNK_NEW;
}

static void stream_accept(image_stream_t *stream, uint16_t offset, uint8_t count) {
    stream->last_offset = offset;
    stream->last_count  = count;
    stream->expected += count;
}

static uint8_t image_begin(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    if (!display_ready) return STATUS_INVALID;
    /* A rotation set just before must take effect before the window is
     * checked, rather than at the next tick (which would drop the image). */
    apply_rotation();
    if (!window_fits(applied_rotation, x, y, w, h)) return STATUS_INVALID;
    splash_active = false;
    fill(0, 0, width - 1, height - 1, BLACK);
    qp_viewport(target, x, y, x + w - 1, y + h - 1);
    image_active = true;
    image_generation++;
    stream_begin(&local_stream, w, h);
    return STATUS_OK;
}

/* Pixels are big-endian RGB565, the surface's native byte order. */
static uint8_t image_data(uint16_t offset, uint8_t count, const uint8_t *bytes) {
    if (!image_active) return STATUS_INVALID;
    chunk_kind_t kind = stream_check(&local_stream, offset, count);
    if (kind == CHUNK_REPEAT) return STATUS_OK;
    if (kind == CHUNK_INVALID) return STATUS_INVALID;
    uint16_t pixels[SCREENS_IMAGE_PIXELS_PER_PACKET];
    memcpy(pixels, bytes, count * sizeof(uint16_t));
    qp_pixdata(target, pixels, count);
    image_generation++;
    stream_accept(&local_stream, offset, count);
    return STATUS_OK;
}

//----------------------------------------------------------
// Saved images

/* Each half keeps the image it showed at the last Save in its own flash,
 * just below the wear-levelling EEPROM: a header page, then the whole
 * screen's pixels as held in the surface buffer.  The header is written
 * last, so an interrupted save leaves nothing valid behind. */
#define SAVED_IMAGE_MAGIC 0x4c4c4931UL /* "LLI1" */
#define SAVED_IMAGE_PIXELS (PANEL_WIDTH * PANEL_HEIGHT)
#define SAVED_IMAGE_BYTES (SAVED_IMAGE_PIXELS * 2)
#define SAVED_IMAGE_PAGES ((SAVED_IMAGE_BYTES + FLASH_PAGE_SIZE - 1) / FLASH_PAGE_SIZE)
/* One aligned 64 KiB block, so a save erases it with a single block erase:
 * one stall of roughly 150 ms with interrupts off, instead of sixteen
 * 45 ms sector erases.  Either way the split link misses transactions while
 * the flash is busy, so the pause is felt on both halves. */
#define SAVED_IMAGE_BLOCK_SIZE (64 * 1024)
#define SAVED_IMAGE_OFFSET ((((WEAR_LEVELING_RP2040_FLASH_BASE) - SAVED_IMAGE_BLOCK_SIZE) / SAVED_IMAGE_BLOCK_SIZE) * SAVED_IMAGE_BLOCK_SIZE)
#define SAVED_IMAGE_PAGES_PER_STEP 8

_Static_assert(FLASH_PAGE_SIZE + SAVED_IMAGE_BYTES <= SAVED_IMAGE_BLOCK_SIZE, "Saved image does not fit its flash block");
_Static_assert(SAVED_IMAGE_OFFSET + SAVED_IMAGE_BLOCK_SIZE <= (WEAR_LEVELING_RP2040_FLASH_BASE), "Saved image overlaps the EEPROM area");
_Static_assert(SAVED_IMAGE_OFFSET >= 0x100000, "Saved image region must lie well clear of the firmware");

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint8_t  rotation;
    uint8_t  reserved[3];
    uint32_t checksum;
} saved_image_header_t;

enum { JOB_IDLE, JOB_ERASE, JOB_PROGRAM, JOB_HEADER };

static struct {
    uint8_t              state;
    bool                 store; /* false: only invalidate the saved image */
    bool                 header_erased;
    uint16_t             page;
    uint32_t             generation;
    saved_image_header_t header;
} job;

extern const uint8_t __flash_binary_end;

static bool saved_region_usable(void) {
    return (uintptr_t)&__flash_binary_end <= XIP_BASE + SAVED_IMAGE_OFFSET;
}

static const uint8_t *saved_image_flash(void) {
    return (const uint8_t *)(XIP_BASE + SAVED_IMAGE_OFFSET);
}

static const uint8_t *surface_pixels(void) {
    return ((surface_painter_device_t *)surface)->buffer;
}

static uint32_t pixels_checksum(const uint8_t *bytes) {
    uint32_t result = 2166136261UL;
    for (size_t i = 0; i < SAVED_IMAGE_BYTES; ++i) {
        result ^= bytes[i];
        result *= 16777619UL;
    }
    return result;
}

static bool saved_image_valid(void) {
    const saved_image_header_t *header = (const saved_image_header_t *)saved_image_flash();
    return saved_region_usable() && job.state == JOB_IDLE && header->magic == SAVED_IMAGE_MAGIC;
}

/* Shows the saved image if it was taken in the current orientation. */
static bool saved_image_show(void) {
    if (!saved_image_valid()) return false;
    const saved_image_header_t *header = (const saved_image_header_t *)saved_image_flash();
    const uint8_t              *pixels = saved_image_flash() + FLASH_PAGE_SIZE;
    if (header->rotation != applied_rotation || pixels_checksum(pixels) != header->checksum) return false;
    qp_viewport(target, 0, 0, width - 1, height - 1);
    qp_pixdata(target, pixels, SAVED_IMAGE_PIXELS);
    splash_active = false;
    image_active  = true;
    image_generation++;
    stream_begin(&local_stream, 0, 0);
    return true;
}

static void job_start(bool store) {
    job.state         = JOB_ERASE;
    job.store         = store;
    job.header_erased = false;
    job.page          = 0;
    job.generation    = image_generation;
}

/* Called on Save: keep the image being shown, or drop the saved one. */
static void saved_image_store(void) {
    if (!saved_region_usable() || !display_ready) return;
    if (!image_active) {
        if (saved_image_valid() || job.state != JOB_IDLE) job_start(false);
        return;
    }
    job_start(true);
    job.header = (saved_image_header_t){.magic = SAVED_IMAGE_MAGIC, .rotation = applied_rotation, .checksum = pixels_checksum(surface_pixels())};
}

static void saved_image_forget(void) {
    if (saved_region_usable() && (saved_image_valid() || job.state != JOB_IDLE)) job_start(false);
}

static void program_page(uint32_t offset, const uint8_t *page) {
    uint32_t interrupts = save_and_disable_interrupts();
    flash_range_program(SAVED_IMAGE_OFFSET + offset, page, FLASH_PAGE_SIZE);
    restore_interrupts(interrupts);
}

/* Advances a pending save a little per main-loop pass. */
static void saved_image_step(void) {
    static uint8_t page[FLASH_PAGE_SIZE];
    if (job.state == JOB_IDLE) return;
    if (job.store && job.generation != image_generation) {
        /* The image changed mid-save.  Once the header is erased nothing
         * stale remains; before that, the old image must still be dropped,
         * since Save asked to replace it. */
        if (job.header_erased) {
            job.state = JOB_IDLE;
            return;
        }
        job.store = false;
    }
    switch (job.state) {
        case JOB_ERASE: {
            uint32_t interrupts = save_and_disable_interrupts();
            if (job.store) {
                flash_range_erase(SAVED_IMAGE_OFFSET, SAVED_IMAGE_BLOCK_SIZE);
            } else {
                /* Erasing the header page's sector invalidates the image. */
                flash_range_erase(SAVED_IMAGE_OFFSET, FLASH_SECTOR_SIZE);
            }
            restore_interrupts(interrupts);
            job.header_erased = true;
            job.state         = job.store ? JOB_PROGRAM : JOB_IDLE;
            break;
        }
        case JOB_PROGRAM:
            for (uint8_t i = 0; i < SAVED_IMAGE_PAGES_PER_STEP && job.page < SAVED_IMAGE_PAGES; ++i, ++job.page) {
                uint32_t       offset = (uint32_t)job.page * FLASH_PAGE_SIZE;
                const uint8_t *source = surface_pixels() + offset;
                if (offset + FLASH_PAGE_SIZE > SAVED_IMAGE_BYTES) {
                    memset(page, 0xff, sizeof(page));
                    memcpy(page, source, SAVED_IMAGE_BYTES - offset);
                    source = page;
                }
                program_page(FLASH_PAGE_SIZE + offset, source);
            }
            if (job.page == SAVED_IMAGE_PAGES) job.state = JOB_HEADER;
            break;
        case JOB_HEADER:
            memset(page, 0xff, sizeof(page));
            memcpy(page, &job.header, sizeof(job.header));
            program_page(0, page);
            job.state = JOB_IDLE;
            break;
    }
}

static void image_clear(void) {
    saved_image_forget();
    if (!image_active) return;
    image_active = false;
    image_generation++;
    layout_dirty = true;
}

//----------------------------------------------------------
// Split sync

static void sync_callback(uint8_t m2s_size, const void *m2s_buffer, uint8_t s2m_size, void *s2m_buffer) {
    const uint8_t *message = m2s_buffer;
    uint8_t        status  = STATUS_INVALID;

    if (m2s_size >= 1) {
        switch (message[0]) {
            case SYNC_SETTINGS: {
                if (m2s_size < 5) break;
                uint16_t offset = read_u16(&message[1]);
                uint8_t  length = message[3];
                uint8_t  flags  = message[4];
                if (length > m2s_size - 5 || offset > sizeof(staging) || length > sizeof(staging) - offset) break;
                if (staging_ready) {
                    status = STATUS_UNREACHABLE; /* previous block not applied yet */
                    break;
                }
                memcpy((uint8_t *)&staging + offset, &message[5], length);
                if (flags & SYNC_FLAG_LAST) {
                    staging_commit = flags & SYNC_FLAG_COMMIT;
                    staging_mark   = queue_head;
                    BARRIER();
                    staging_ready = true;
                }
                status = STATUS_OK;
                break;
            }
            case SYNC_IMAGE_BEGIN:
            case SYNC_IMAGE_DATA:
            case SYNC_IMAGE_CLEAR: {
                /* Validate here so the master can report errors to the host,
                 * then let the main loop draw. */
                if (message[0] == SYNC_IMAGE_BEGIN) {
                    if (m2s_size < 9) break;
                    uint16_t x = read_u16(&message[1]), y = read_u16(&message[3]);
                    uint16_t w = read_u16(&message[5]), h = read_u16(&message[7]);
                    /* The master finishes syncing settings before it forwards
                     * a window; check against them even if the main loop has
                     * not applied them yet.  It does so before drawing. */
                    const screens_settings_t *latest = staging_ready ? &staging : &settings;
                    if (!display_ready || !window_fits(latest->half[local_half()].rotation & 3, x, y, w, h)) break;
                } else if (message[0] == SYNC_IMAGE_DATA) {
                    if (m2s_size < 4) break;
                    uint16_t     offset = read_u16(&message[1]);
                    uint8_t      count  = message[3];
                    chunk_kind_t kind   = stream_check(&remote_stream, offset, count);
                    if (kind == CHUNK_INVALID || m2s_size < 4 + 2 * count) break;
                    if (kind == CHUNK_REPEAT) {
                        status = STATUS_OK;
                        break;
                    }
                }
                uint8_t next = (queue_head + 1) % SYNC_QUEUE_LENGTH;
                if (next == queue_tail) {
                    status = STATUS_UNREACHABLE; /* queue full; retry */
                    break;
                }
                if (message[0] == SYNC_IMAGE_BEGIN) {
                    stream_begin(&remote_stream, read_u16(&message[5]), read_u16(&message[7]));
                } else if (message[0] == SYNC_IMAGE_DATA) {
                    stream_accept(&remote_stream, read_u16(&message[1]), message[3]);
                }
                memcpy(queue[queue_head], message, m2s_size);
                BARRIER();
                queue_head = next;
                status     = STATUS_OK;
                break;
            }
            case SYNC_PING: {
                /* Diagnostics: report this half's sync state. */
                uint8_t *reply = s2m_buffer;
                if (s2m_size >= 8) {
                    reply[1] = queue_head;
                    reply[2] = queue_tail;
                    reply[3] = staging_ready;
                    reply[4] = display_ready;
                    reply[5] = image_active;
                    reply[6] = settings.half[local_half()].rotation;
                    reply[7] = applied_rotation;
                }
                status = STATUS_OK;
                break;
            }
            default:
                break;
        }
    }
    if (s2m_size >= 1) ((uint8_t *)s2m_buffer)[0] = status;
}

/* Applies a settings block received by the transport thread. */
static void save_image_if_due(void) {
    if (image_save_pending && queue_tail == image_save_mark) {
        image_save_pending = false;
        saved_image_store();
    }
}

static void apply_staging(void) {
    if (!staging_ready) return;
    BARRIER();
    settings     = staging;
    bool    commit = staging_commit;
    uint8_t mark   = staging_mark;
    BARRIER();
    staging_ready = false; /* the transport thread may now reuse staging */
    settings_changed();
    if (commit) {
        settings_store();
        /* Saved once the image packets that arrived before this Save have
         * been drawn, which may be now. */
        image_save_pending = true;
        image_save_mark    = mark;
        save_image_if_due();
    }
}

static void drain_queue(void) {
    save_image_if_due();
    while (queue_tail != queue_head) {
        BARRIER();
        const uint8_t *message = queue[queue_tail];
        switch (message[0]) {
            case SYNC_IMAGE_BEGIN:
                /* The transport thread checked this window against settings
                 * it may have staged after this task last looked. */
                apply_staging();
                image_begin(read_u16(&message[1]), read_u16(&message[3]), read_u16(&message[5]), read_u16(&message[7]));
                break;
            case SYNC_IMAGE_DATA:
                image_data(read_u16(&message[1]), message[3], &message[4]);
                break;
            case SYNC_IMAGE_CLEAR:
                image_clear();
                break;
        }
        BARRIER();
        queue_tail = (queue_tail + 1) % SYNC_QUEUE_LENGTH;
        save_image_if_due();
    }
}

static uint8_t forward(const uint8_t *message, uint8_t length) {
    uint8_t status = STATUS_UNREACHABLE;
    if (!is_keyboard_master() || !is_transport_connected()) return STATUS_UNREACHABLE;
    if (!transaction_rpc_exec(LAYERLED_SCREENS_SYNC, length, message, sizeof(status), &status)) return STATUS_UNREACHABLE;
    return status;
}

static bool send_settings_chunk(const screens_settings_t *source, uint16_t *offset, bool commit) {
    uint8_t packet[5 + SYNC_SETTINGS_CHUNK];
    uint8_t length = sizeof(*source) - *offset;
    if (length > SYNC_SETTINGS_CHUNK) length = SYNC_SETTINGS_CHUNK;
    bool last = *offset + length == sizeof(*source);
    packet[0] = SYNC_SETTINGS;
    packet[1] = *offset & 0xff;
    packet[2] = *offset >> 8;
    packet[3] = length;
    packet[4] = (last ? SYNC_FLAG_LAST : 0) | (last && commit ? SYNC_FLAG_COMMIT : 0);
    memcpy(&packet[5], (const uint8_t *)source + *offset, length);
    if (forward(packet, 5 + length) != STATUS_OK) return false;
    *offset += length;
    return true;
}

/* Sends one chunk of the pending saved snapshot, else of the live settings. */
static bool sync_step(void) {
    if (commit_pending) {
        if (!send_settings_chunk(&saved, &commit_offset, true)) return false;
        if (commit_offset == sizeof(saved)) {
            commit_pending = false;
            if (memcmp(&saved, &settings, sizeof(settings)) != 0) {
                sync_pending = true;
                sync_offset  = 0;
            }
        }
        return true;
    }
    if (sync_pending) {
        if (!send_settings_chunk(&settings, &sync_offset, false)) return false;
        if (sync_offset == sizeof(settings)) sync_pending = false;
    }
    return true;
}

/* Completes any settings sync before an image is forwarded, so the other
 * half checks the window against the current rotation. */
static bool sync_flush(void) {
    uint32_t start = timer_read32();
    while (commit_pending || sync_pending) {
        if (!is_transport_connected() || timer_elapsed32(start) > 50) return false;
        if (!sync_step()) wait_ms(1);
    }
    return true;
}

void screens_post_init(void) {
    transaction_register_rpc(LAYERLED_SCREENS_SYNC, sync_callback);
}

void screens_task(void) {
    saved_image_step();
    if (!is_keyboard_master()) {
        apply_staging();
        drain_queue();
        return;
    }

    bool connected = is_transport_connected();
    if (connected && !transport_was_connected) {
        /* The other half boots from its own EEPROM copy; bring it in line
         * with the USB half. */
        commit_offset = 0;
        sync_pending  = true;
        sync_offset   = 0;
    }
    transport_was_connected = connected;
    if ((commit_pending || sync_pending) && connected && timer_expired32(timer_read32(), sync_retry_at)) {
        if (!sync_step()) sync_retry_at = timer_read32() + TICK_MS;
    }
}

//----------------------------------------------------------
// Vial commands

static void reply(uint8_t *data, uint8_t status) {
    memset(data, 0, VIAL_RAW_EPSIZE);
    data[0] = status;
}

void screens_vial_command(uint8_t *data, uint8_t length) {
    if (length != VIAL_RAW_EPSIZE) return;
    uint8_t operation = data[2];
    if (operation != OP_CAPABILITIES && operation != OP_GET_SETTINGS && operation != OP_DIAGNOSTICS && !vial_unlocked) {
        reply(data, STATUS_LOCKED);
        return;
    }

    switch (operation) {
        case OP_CAPABILITIES:
            reply(data, STATUS_OK);
            data[1]  = SCREENS_PROTOCOL_VERSION;
            data[2]  = SCREENS_WIDGET_COUNT;
            data[3]  = SCREENS_SLOT_COUNT;
            data[4]  = SCREENS_TEXT_LINES;
            data[5]  = SCREENS_TEXT_LENGTH;
            data[6]  = SCREENS_LAYER_NAMES;
            data[7]  = SCREENS_LAYER_NAME_LENGTH;
            data[8]  = PANEL_WIDTH & 0xff;
            data[9]  = PANEL_WIDTH >> 8;
            data[10] = PANEL_HEIGHT & 0xff;
            data[11] = PANEL_HEIGHT >> 8;
            data[12] = sizeof(screens_settings_t) & 0xff;
            data[13] = sizeof(screens_settings_t) >> 8;
            data[14] = SCREENS_IMAGE_PIXELS_PER_PACKET;
            data[15] = local_half();
            data[16] = is_transport_connected();
            data[17] = image_active;
            for (uint8_t widget = 1; widget < SCREENS_WIDGET_COUNT; ++widget) {
                data[17 + widget] = display_ready ? widget_reported_height(widget) : 0;
            }
            data[17 + SCREENS_WIDGET_COUNT]     = TOP_MARGIN;
            data[17 + SCREENS_WIDGET_COUNT + 1] = GAP;
            break;
        case OP_GET_SETTINGS:
        case OP_SET_SETTINGS: {
            uint16_t offset = read_u16(&data[3]);
            uint8_t  count  = data[5];
            if (count > 26 || offset > sizeof(settings) || count > sizeof(settings) - offset) {
                reply(data, STATUS_INVALID);
                break;
            }
            if (operation == OP_GET_SETTINGS) {
                reply(data, STATUS_OK);
                data[1] = count;
                memcpy(&data[2], (const uint8_t *)&settings + offset, count);
            } else {
                memcpy((uint8_t *)&settings + offset, &data[6], count);
                settings_changed();
                reply(data, STATUS_OK);
            }
            break;
        }
        case OP_SAVE:
            settings_store();
            saved_image_store();
            saved          = settings;
            commit_pending = true;
            commit_offset  = 0;
            reply(data, STATUS_OK);
            break;
        case OP_RESET:
            settings_defaults();
            settings_changed();
            reply(data, STATUS_OK);
            break;
        case OP_IMAGE_BEGIN:
        case OP_IMAGE_DATA:
        case OP_IMAGE_CLEAR: {
            uint8_t half = data[3];
            uint8_t status;
            if (half >= SCREENS_HALF_COUNT) {
                status = STATUS_INVALID;
            } else if (operation == OP_IMAGE_BEGIN) {
                if (half == local_half()) {
                    status = image_begin(read_u16(&data[4]), read_u16(&data[6]), read_u16(&data[8]), read_u16(&data[10]));
                } else if (!sync_flush()) {
                    status = STATUS_UNREACHABLE;
                } else {
                    uint8_t message[9] = {SYNC_IMAGE_BEGIN};
                    memcpy(&message[1], &data[4], 8);
                    status = forward(message, sizeof(message));
                }
            } else if (operation == OP_IMAGE_DATA) {
                uint8_t count = data[6];
                if (count == 0 || count > SCREENS_IMAGE_PIXELS_PER_PACKET) {
                    status = STATUS_INVALID;
                } else if (half == local_half()) {
                    status = image_data(read_u16(&data[4]), count, &data[7]);
                } else {
                    uint8_t message[4 + 2 * SCREENS_IMAGE_PIXELS_PER_PACKET] = {SYNC_IMAGE_DATA, data[4], data[5], count};
                    memcpy(&message[4], &data[7], 2 * count);
                    status = forward(message, 4 + 2 * count);
                }
            } else if (half == local_half()) {
                image_clear();
                status = STATUS_OK;
            } else {
                uint8_t message[1] = {SYNC_IMAGE_CLEAR};
                status             = forward(message, sizeof(message));
            }
            reply(data, status);
            break;
        }
        case OP_DIAGNOSTICS: {
            /* Read-only: whether a ping RPC to the other half succeeds, and
             * that half's queue and settings state. */
            uint8_t ping[1] = {SYNC_PING};
            uint8_t remote[8] = {0xff};
            bool    connected = is_keyboard_master() && is_transport_connected();
            bool    rpc_ok    = connected && transaction_rpc_exec(LAYERLED_SCREENS_SYNC, sizeof(ping), ping, sizeof(remote), remote);
            reply(data, STATUS_OK);
            data[1] = connected;
            data[2] = rpc_ok;
            memcpy(&data[3], remote, sizeof(remote));
            data[11] = commit_pending;
            data[12] = sync_pending;
            data[13] = sync_offset & 0xff;
            data[14] = sync_offset >> 8;
            break;
        }
        default:
            reply(data, STATUS_INVALID);
            break;
    }
}
