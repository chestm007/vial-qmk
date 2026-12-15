#include QMK_KEYBOARD_H
#include "layer_lighting.h"
#ifdef LAYERLED_SCREENS_ENABLE
#    include "screens.h"
#endif

layer_state_t layer_state_set_user(layer_state_t state) {
    layer_lighting_layer_changed();
    return state;
}

void keyboard_post_init_user(void) {
    layer_lighting_init();
#ifdef LAYERLED_SCREENS_ENABLE
    screens_post_init();
#endif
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

/* Unlike matrix_scan_user(), this also runs on the half without USB, which
 * has to store and apply what the USB half sends it. */
void housekeeping_task_user(void) {
    layer_lighting_housekeeping();
#ifdef LAYERLED_SCREENS_ENABLE
    screens_task();
#endif
}

bool rgb_matrix_indicators_user(void) {
    return layer_lighting_rgb_indicators();
}

void vial_handle_custom_cmd_kb(uint8_t *data, uint8_t length) {
#ifdef LAYERLED_SCREENS_ENABLE
    if (length > 2 && data[2] >= SCREENS_OP_FIRST && data[2] <= SCREENS_OP_LAST) {
        screens_vial_command(data, length);
        return;
    }
#endif
    layer_lighting_vial_command(data, length);
}
