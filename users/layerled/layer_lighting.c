#include "layer_lighting.h"

#include <stddef.h>
#include <string.h>

#include "eeprom.h"
#include "rgb_matrix.h"
#include "timer.h"
#include "split_util.h"
#include "transactions.h"
#include "transport.h"
#include "vial.h"

#define LAYER_LIGHTING_MAGIC 0x4c4c5231UL /* "LLR1" */
#define LAYER_LIGHTING_DEFAULT_HOLD_MS 500
#define LAYER_LIGHTING_SELECTOR_BYTES ((LAYER_LIGHTING_LAYER_COUNT * LAYER_LIGHTING_KEY_COUNT * LAYER_LIGHTING_STATE_COUNT + 1) / 2)
#define LAYER_LIGHTING_PROFILE_BYTES (sizeof(layer_lighting_profile_t))
#define LAYER_LIGHTING_SYNC_PROFILE 0
#define LAYER_LIGHTING_SYNC_RUNTIME 1
#define LAYER_LIGHTING_SYNC_COMMIT 2
/* QMK split RPC buffers are 32 bytes; four are used by our packet header. */
#define LAYER_LIGHTING_SYNC_CHUNK 28
#define LAYER_LIGHTING_KEY_MASK (LAYER_LIGHTING_KEY_COUNT >= 64 ? UINT64_MAX : (((uint64_t)1 << LAYER_LIGHTING_KEY_COUNT) - 1))

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint8_t  version;
    uint8_t  enabled;
    uint16_t hold_ms;
    rgb_t    palette[LAYER_LIGHTING_PALETTE_COUNT];
    uint8_t  selectors[LAYER_LIGHTING_SELECTOR_BYTES];
    uint32_t checksum;
} layer_lighting_profile_t;

_Static_assert(LAYER_LIGHTING_PROFILE_BYTES <= LAYER_LIGHTING_EEPROM_RESERVE, "Extended RGB profile exceeds its EEPROM reservation");
_Static_assert(LAYER_LIGHTING_EEPROM_ADDR + LAYER_LIGHTING_EEPROM_RESERVE <= TOTAL_EEPROM_BYTE_COUNT, "Extended RGB profile EEPROM reservation is out of bounds");
_Static_assert(LAYER_LIGHTING_KEY_COUNT <= 64, "Key state masks hold at most 64 key LEDs");
_Static_assert(LAYER_LIGHTING_KEY_COUNT <= RGB_MATRIX_LED_COUNT, "More key LEDs configured than the board has");
_Static_assert(LAYER_LIGHTING_LAYER_COUNT <= 32, "Layer state holds at most 32 layers");

/* Key slots are the LEDs referenced by the matrix, in ascending LED index
 * order.  LEDs with no switch (e.g. underglow) keep the normal effect. */
static uint8_t                  slot_led[LAYER_LIGHTING_KEY_COUNT];
static uint8_t                  led_slot[RGB_MATRIX_LED_COUNT];
static bool                     key_map_valid;

static layer_lighting_profile_t profile;
static uint64_t                 pressed_mask;
static uint64_t                 held_mask;
static layer_state_t            remote_layer_state;
static uint32_t                 pressed_at[LAYER_LIGHTING_KEY_COUNT];
static bool                     runtime_dirty;
static bool                     transport_was_connected;
static uint16_t                 profile_sync_offset;

/* Save sends this snapshot for the other half to store as well; edits made
 * while it is in flight are resent afterwards. */
static layer_lighting_profile_t saved_profile;
static bool                     commit_pending;
static uint16_t                 commit_offset;

/* Other half: the profile as of the last commit, copied by the transport
 * thread and written to EEPROM by the main loop. */
#define BARRIER() __asm__ volatile("" ::: "memory")
static layer_lighting_profile_t commit_copy;
static volatile bool            commit_requested;

static uint32_t profile_checksum(const layer_lighting_profile_t *value) {
    const uint8_t *bytes = (const uint8_t *)value;
    uint32_t       result = 2166136261UL;
    for (size_t i = 0; i < offsetof(layer_lighting_profile_t, checksum); ++i) {
        result ^= bytes[i];
        result *= 16777619UL;
    }
    return result;
}

static uint16_t selector_index(uint8_t layer, uint8_t key, uint8_t state) {
    return ((uint16_t)layer * LAYER_LIGHTING_KEY_COUNT + key) * LAYER_LIGHTING_STATE_COUNT + state;
}

static uint8_t selector_get(uint8_t layer, uint8_t key, uint8_t state) {
    uint16_t index = selector_index(layer, key, state);
    uint8_t  value = profile.selectors[index / 2];
    return (index & 1) ? value >> 4 : value & 0x0f;
}

static void selector_set(uint8_t layer, uint8_t key, uint8_t state, uint8_t value) {
    uint16_t index = selector_index(layer, key, state);
    uint8_t *slot  = &profile.selectors[index / 2];
    value &= 0x0f;
    if (index & 1) {
        *slot = (*slot & 0x0f) | (value << 4);
    } else {
        *slot = (*slot & 0xf0) | value;
    }
}

static void profile_defaults(void) {
    static const rgb_t defaults[] = {
        {0, 255, 255}, {0, 64, 255}, {255, 128, 0}, {0, 255, 0}, {255, 0, 128}, {255, 0, 0},
        {255, 255, 255}, {255, 220, 0}, {80, 80, 80}, {160, 0, 255}, {0, 180, 120}, {255, 80, 0},
        {0, 120, 255}, {255, 0, 220}, {180, 255, 0},
    };

    memset(&profile, 0, sizeof(profile));
    profile.magic   = LAYER_LIGHTING_MAGIC;
    profile.version = LAYER_LIGHTING_PROTOCOL_VERSION;
    profile.enabled = 1;
    profile.hold_ms = LAYER_LIGHTING_DEFAULT_HOLD_MS;
    memcpy(profile.palette, defaults, sizeof(defaults));
    for (uint8_t layer = 0; layer < LAYER_LIGHTING_LAYER_COUNT; ++layer) {
        for (uint8_t key = 0; key < LAYER_LIGHTING_KEY_COUNT; ++key) {
            selector_set(layer, key, LAYER_LIGHTING_UP, layer + 1);
            selector_set(layer, key, LAYER_LIGHTING_DOWN, 7);
            selector_set(layer, key, LAYER_LIGHTING_HELD, 8);
        }
    }
    profile.checksum = profile_checksum(&profile);
}

static bool profile_is_valid(const layer_lighting_profile_t *value) {
    return value->magic == LAYER_LIGHTING_MAGIC && value->version == LAYER_LIGHTING_PROTOCOL_VERSION &&
           value->enabled <= 1 && value->hold_ms >= 50 && value->hold_ms <= 5000 &&
           value->checksum == profile_checksum(value);
}

static void mark_profile_changed(void) {
    profile.checksum    = profile_checksum(&profile);
    profile_sync_offset = 0;
}

static void build_key_map(void) {
    bool keyed[RGB_MATRIX_LED_COUNT] = {false};
    for (uint8_t row = 0; row < MATRIX_ROWS; ++row) {
        for (uint8_t col = 0; col < MATRIX_COLS; ++col) {
            uint8_t led = g_led_config.matrix_co[row][col];
            if (led < RGB_MATRIX_LED_COUNT) keyed[led] = true;
        }
    }

    uint8_t count = 0;
    for (uint8_t led = 0; led < RGB_MATRIX_LED_COUNT; ++led) {
        led_slot[led] = NO_LED;
        if (!keyed[led]) continue;
        if (count < LAYER_LIGHTING_KEY_COUNT) {
            slot_led[count] = led;
            led_slot[led]   = count;
        }
        ++count;
    }
    /* A mismatch means LAYER_LIGHTING_KEY_COUNT is wrong for this board;
     * leave the normal RGB effect in charge rather than misplace colours. */
    key_map_valid = count == LAYER_LIGHTING_KEY_COUNT;
}

static int slot_for_matrix(uint8_t row, uint8_t col) {
    if (!key_map_valid || row >= MATRIX_ROWS || col >= MATRIX_COLS) return -1;
    uint8_t led = g_led_config.matrix_co[row][col];
    return led >= RGB_MATRIX_LED_COUNT || led_slot[led] == NO_LED ? -1 : led_slot[led];
}

static uint8_t active_selector(uint8_t slot, uint8_t state) {
    layer_state_t active = (is_keyboard_master() ? layer_state : remote_layer_state) | default_layer_state;
    for (int8_t layer = LAYER_LIGHTING_LAYER_COUNT - 1; layer >= 0; --layer) {
        if (!(active & ((layer_state_t)1 << layer))) continue;
        uint8_t selector = selector_get(layer, slot, state);
        if (selector) return selector;
    }
    return 1; /* profile data is invalid only if its fallback palette was erased */
}

static uint8_t state_for_slot(uint8_t slot) {
    uint64_t bit = (uint64_t)1 << slot;
    if (held_mask & bit) return LAYER_LIGHTING_HELD;
    if (pressed_mask & bit) return LAYER_LIGHTING_DOWN;
    return LAYER_LIGHTING_UP;
}

static void sync_callback(uint8_t m2s_size, const void *m2s_buffer, uint8_t s2m_size, void *s2m_buffer) {
    const uint8_t *message = m2s_buffer;
    if (m2s_size < 1) return;

    if (message[0] == LAYER_LIGHTING_SYNC_COMMIT) {
        /* Status 0 once the profile streamed just before this is queued for
         * storing; 1 while the previous commit is still being written. */
        uint8_t status = 1;
        if (!commit_requested) {
            memcpy(&commit_copy, &profile, sizeof(commit_copy));
            BARRIER();
            commit_requested = true;
            status           = 0;
        }
        if (s2m_size >= 1) ((uint8_t *)s2m_buffer)[0] = status;
        return;
    }

    if (message[0] == LAYER_LIGHTING_SYNC_PROFILE) {
        if (m2s_size < 4) return;
        uint16_t offset = message[1] | ((uint16_t)message[2] << 8);
        uint8_t length = message[3];
        if (length > m2s_size - 4 || offset > LAYER_LIGHTING_PROFILE_BYTES || length > LAYER_LIGHTING_PROFILE_BYTES - offset) return;
        memcpy((uint8_t *)&profile + offset, &message[4], length);
    } else if (message[0] == LAYER_LIGHTING_SYNC_RUNTIME && m2s_size == 17 + sizeof(layer_state_t)) {
        memcpy(&pressed_mask, &message[1], sizeof(pressed_mask));
        memcpy(&held_mask, &message[9], sizeof(held_mask));
        memcpy(&remote_layer_state, &message[17], sizeof(remote_layer_state));
        pressed_mask &= LAYER_LIGHTING_KEY_MASK;
        held_mask &= LAYER_LIGHTING_KEY_MASK;
    }
}

void layer_lighting_init(void) {
    eeprom_read_block(&profile, (const void *)LAYER_LIGHTING_EEPROM_ADDR, sizeof(profile));
    if (!profile_is_valid(&profile)) {
        profile_defaults();
    }
    build_key_map();
    transaction_register_rpc(LAYER_LIGHTING_SYNC, sync_callback);
    runtime_dirty = true;
}

void layer_lighting_key_event(uint8_t row, uint8_t col, bool pressed) {
    if (!is_keyboard_master()) return;
    int slot = slot_for_matrix(row, col);
    if (slot < 0) return;
    uint64_t bit = (uint64_t)1 << slot;
    if (pressed) {
        pressed_mask |= bit;
        held_mask &= ~bit;
        pressed_at[slot] = timer_read32();
    } else {
        pressed_mask &= ~bit;
        held_mask &= ~bit;
    }
    runtime_dirty = true;
}

void layer_lighting_layer_changed(void) {
    runtime_dirty = true;
}

void layer_lighting_task(void) {
    if (is_keyboard_master()) {
        bool transport_connected = is_transport_connected();
        if (transport_connected && !transport_was_connected) {
            /* A freshly connected slave has its own EEPROM image; hydrate it
             * from the USB/master half before relying on local rendering. */
            profile_sync_offset = 0;
            commit_offset = 0;
            runtime_dirty = true;
        }
        transport_was_connected = transport_connected;

        uint64_t remaining = pressed_mask & ~held_mask;
        for (uint8_t slot = 0; slot < LAYER_LIGHTING_KEY_COUNT; ++slot) {
            uint64_t bit = (uint64_t)1 << slot;
            if (!(remaining & bit)) continue;
            if (timer_elapsed32(pressed_at[slot]) >= profile.hold_ms) {
                held_mask |= bit;
                runtime_dirty = true;
            }
        }

        /* Only one RPC may be in flight for this transaction ID per scan.
         * Runtime state has priority so layer changes reach the slave
         * immediately; profile hydration resumes on the following scans. */
        if (runtime_dirty && transport_connected) {
            uint8_t packet[17 + sizeof(layer_state_t)] = {LAYER_LIGHTING_SYNC_RUNTIME};
            memcpy(&packet[1], &pressed_mask, sizeof(pressed_mask));
            memcpy(&packet[9], &held_mask, sizeof(held_mask));
            memcpy(&packet[17], &layer_state, sizeof(layer_state));
            if (transaction_rpc_send(LAYER_LIGHTING_SYNC, sizeof(packet), packet)) runtime_dirty = false;
        } else if (commit_pending && transport_connected) {
            if (commit_offset < LAYER_LIGHTING_PROFILE_BYTES) {
                uint8_t  packet[4 + LAYER_LIGHTING_SYNC_CHUNK];
                uint16_t bytes_left = LAYER_LIGHTING_PROFILE_BYTES - commit_offset;
                uint8_t  length     = bytes_left > LAYER_LIGHTING_SYNC_CHUNK ? LAYER_LIGHTING_SYNC_CHUNK : bytes_left;
                packet[0] = LAYER_LIGHTING_SYNC_PROFILE;
                packet[1] = commit_offset & 0xff;
                packet[2] = commit_offset >> 8;
                packet[3] = length;
                memcpy(&packet[4], (const uint8_t *)&saved_profile + commit_offset, length);
                if (transaction_rpc_send(LAYER_LIGHTING_SYNC, length + 4, packet)) commit_offset += length;
            } else {
                uint8_t packet[1] = {LAYER_LIGHTING_SYNC_COMMIT};
                uint8_t status    = 1;
                if (transaction_rpc_exec(LAYER_LIGHTING_SYNC, sizeof(packet), packet, sizeof(status), &status) && status == 0) {
                    commit_pending = false;
                    /* The snapshot overwrote the other half's live profile. */
                    if (memcmp(&saved_profile, &profile, sizeof(profile)) != 0) profile_sync_offset = 0;
                }
            }
        } else if (profile_sync_offset < LAYER_LIGHTING_PROFILE_BYTES && transport_connected) {
            uint8_t  packet[4 + LAYER_LIGHTING_SYNC_CHUNK];
            uint16_t bytes_left = LAYER_LIGHTING_PROFILE_BYTES - profile_sync_offset;
            uint8_t  length     = bytes_left > LAYER_LIGHTING_SYNC_CHUNK ? LAYER_LIGHTING_SYNC_CHUNK : bytes_left;
            packet[0] = LAYER_LIGHTING_SYNC_PROFILE;
            packet[1] = profile_sync_offset & 0xff;
            packet[2] = profile_sync_offset >> 8;
            packet[3] = length;
            memcpy(&packet[4], (const uint8_t *)&profile + profile_sync_offset, length);
            if (transaction_rpc_send(LAYER_LIGHTING_SYNC, length + 4, packet)) profile_sync_offset += length;
        }

    }
}

void layer_lighting_housekeeping(void) {
    if (!commit_requested) return;
    BARRIER();
    eeprom_update_block(&commit_copy, (void *)LAYER_LIGHTING_EEPROM_ADDR, sizeof(commit_copy));
    BARRIER();
    commit_requested = false;
}

bool layer_lighting_rgb_indicators(void) {
    if (!profile.enabled || !key_map_valid) return false;
    static const uint8_t split[2] = RGB_MATRIX_SPLIT;
    uint8_t first = is_keyboard_left() ? 0 : split[0];
    uint8_t last  = is_keyboard_left() ? split[0] : RGB_MATRIX_LED_COUNT;
    uint8_t value = rgb_matrix_get_val();
    for (uint8_t slot = 0; slot < LAYER_LIGHTING_KEY_COUNT; ++slot) {
        uint8_t led = slot_led[slot];
        if (led < first || led >= last) continue;
        rgb_t color = profile.palette[active_selector(slot, state_for_slot(slot)) - 1];
        /* Scale against full scale, as the RGB matrix effects do, so keys
         * and any non-key LEDs look equally bright at the same setting. */
        rgb_matrix_set_color(led, ((uint16_t)color.r * value) / UINT8_MAX,
                             ((uint16_t)color.g * value) / UINT8_MAX,
                             ((uint16_t)color.b * value) / UINT8_MAX);
    }
    return true;
}

static void response_reset(uint8_t *data, uint8_t status) {
    memset(data, 0, VIAL_RAW_EPSIZE);
    data[0] = status;
}

void layer_lighting_vial_command(uint8_t *data, uint8_t length) {
    if (length != VIAL_RAW_EPSIZE) return;
    uint8_t operation = data[2];
    uint8_t index = data[3];
    /* Reading the profile is safe while locked; only profile mutations follow
     * Vial's normal unlock requirement. */
    if ((operation == 2 || operation == 4 || operation == 6 || operation == 7 || operation == 8) && !vial_unlocked) {
        response_reset(data, 1);
        return;
    }

    switch (operation) {
        case 0: /* capabilities */
            response_reset(data, 0);
            data[1] = LAYER_LIGHTING_PROTOCOL_VERSION;
            data[2] = LAYER_LIGHTING_LAYER_COUNT;
            data[3] = LAYER_LIGHTING_KEY_COUNT;
            data[4] = LAYER_LIGHTING_STATE_COUNT;
            data[5] = LAYER_LIGHTING_PALETTE_COUNT;
            data[6] = LAYER_LIGHTING_SELECTOR_BYTES & 0xff;
            data[7] = LAYER_LIGHTING_SELECTOR_BYTES >> 8;
            break;
        case 1: /* get palette */
            if (index >= LAYER_LIGHTING_PALETTE_COUNT) { response_reset(data, 2); break; }
            response_reset(data, 0);
            data[1] = index;
            data[2] = profile.palette[index].r;
            data[3] = profile.palette[index].g;
            data[4] = profile.palette[index].b;
            break;
        case 2: /* set palette */
            if (index >= LAYER_LIGHTING_PALETTE_COUNT) { response_reset(data, 2); break; }
            profile.palette[index] = (rgb_t){data[4], data[5], data[6]};
            mark_profile_changed();
            response_reset(data, 0);
            break;
        case 3: { /* get packed selectors: offset at [3..4], count [5] */
            uint16_t offset = data[3] | ((uint16_t)data[4] << 8);
            uint8_t count = data[5];
            if (count > 26 || offset > LAYER_LIGHTING_SELECTOR_BYTES || count > LAYER_LIGHTING_SELECTOR_BYTES - offset) { response_reset(data, 2); break; }
            response_reset(data, 0);
            data[1] = count;
            memcpy(&data[2], &profile.selectors[offset], count);
            break;
        }
        case 4: { /* set packed selectors: offset at [3..4], count [5], bytes [6...] */
            uint16_t offset = data[3] | ((uint16_t)data[4] << 8);
            uint8_t count = data[5];
            if (count > 26 || offset > LAYER_LIGHTING_SELECTOR_BYTES || count > LAYER_LIGHTING_SELECTOR_BYTES - offset) { response_reset(data, 2); break; }
            for (uint8_t i = 0; i < count; ++i) {
                if ((data[6 + i] & 0x0f) > LAYER_LIGHTING_PALETTE_COUNT || (data[6 + i] >> 4) > LAYER_LIGHTING_PALETTE_COUNT) { response_reset(data, 2); return; }
            }
            memcpy(&profile.selectors[offset], &data[6], count);
            mark_profile_changed();
            response_reset(data, 0);
            break;
        }
        case 5: /* get options */
            response_reset(data, 0);
            data[1] = profile.enabled;
            data[2] = profile.hold_ms & 0xff;
            data[3] = profile.hold_ms >> 8;
            break;
        case 6: { /* set options */
            uint16_t hold_ms = data[5] | ((uint16_t)data[6] << 8);
            if (data[4] > 1 || hold_ms < 50 || hold_ms > 5000) { response_reset(data, 2); break; }
            profile.enabled = data[4];
            profile.hold_ms = hold_ms;
            mark_profile_changed();
            response_reset(data, 0);
            break;
        }
        case 7: /* commit, on this half and then the other */
            profile.checksum = profile_checksum(&profile);
            eeprom_update_block(&profile, (void *)LAYER_LIGHTING_EEPROM_ADDR, sizeof(profile));
            saved_profile  = profile;
            commit_pending = true;
            commit_offset  = 0;
            response_reset(data, 0);
            break;
        case 8: /* reset */
            profile_defaults();
            mark_profile_changed();
            response_reset(data, 0);
            break;
        case 9: { /* runtime diagnostics */
            layer_state_t effective = is_keyboard_master() ? layer_state : remote_layer_state;
            response_reset(data, 0);
            data[1] = get_highest_layer(effective | default_layer_state);
            memcpy(&data[2], &effective, sizeof(effective));
            data[6] = get_highest_layer(remote_layer_state | default_layer_state);
            memcpy(&data[7], &remote_layer_state, sizeof(remote_layer_state));
            memcpy(&data[11], &pressed_mask, sizeof(pressed_mask));
            memcpy(&data[19], &held_mask, sizeof(held_mask));
            break;
        }
        case 10: { /* effective selector diagnostic; key at [3], state at [4] */
            uint8_t key = data[3];
            uint8_t state = data[4];
            response_reset(data, 0);
            data[1] = (key < LAYER_LIGHTING_KEY_COUNT && state < LAYER_LIGHTING_STATE_COUNT)
                          ? active_selector(key, state) : 0;
            data[2] = get_highest_layer((is_keyboard_master() ? layer_state : remote_layer_state) | default_layer_state);
            break;
        }
        default:
            response_reset(data, 2);
            break;
    }
}
