#include QMK_KEYBOARD_H
#include "layer_lighting.h"

layer_state_t layer_state_set_user(layer_state_t state) {
    layer_lighting_layer_changed();
    return state;
}

void keyboard_post_init_user(void) {
    layer_lighting_init();
    if (!rgb_matrix_is_enabled()) rgb_matrix_enable_noeeprom();
}

/* Runs once per physical event, before tap-hold and combo processing can
 * delay or consume it. */
bool pre_process_record_user(uint16_t keycode, keyrecord_t *record) {
    (void)keycode;
    layer_lighting_key_event(record->event.key.row, record->event.key.col, record->event.pressed);
    return true;
}

void matrix_scan_user(void) {
    layer_lighting_task();
}

bool rgb_matrix_indicators_user(void) {
    return layer_lighting_rgb_indicators();
}

void vial_handle_custom_cmd_kb(uint8_t *data, uint8_t length) {
    layer_lighting_vial_command(data, length);
}
