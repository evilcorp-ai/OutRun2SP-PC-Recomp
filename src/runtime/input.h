#pragma once
#include "runtime/wheel_dinput.h"
#include <stddef.h>
#include <stdint.h>
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct InputState {
    uint8_t steer;       /* 0x28 (full left) .. 0x80 (center) .. 0xD8 (full right) */
    uint8_t gas;         /* 0x10 (released) .. 0xF0 (full throttle) */
    uint8_t brake;       /* 0x10 (released) .. 0xF0 (full brake) */
    uint8_t gear;        /* 1..4 (or 0 for neutral) */
    uint8_t start;       /* 0/1 */
    uint8_t view;        /* 0/1 */
    uint8_t service;     /* 0/1 */
    uint8_t test;        /* 0/1 */
    uint8_t coin_pulse;  /* 1 on rising edge of Coin key/button */
    uint8_t credit_btn;  /* 0/1 */
    uint8_t free_play;   /* 0/1 */
} InputState;

void input_set_free_play(int enabled);
void input_set_smoke_play(int enabled);
void input_configure(float deadzone, int rumble_enabled);
void input_configure_wheel(const WheelConfig* cfg);
void input_notify_device_change(void);
void input_poll(HWND focus_wnd);
const InputState* input_get_state(void);
void input_consume_coin_pulse(void);
int  input_get_gamepad_label(char* out_buf, size_t cap);
void input_shutdown(void);
void input_apply_xbox_state(float lx_norm, float rt_norm, float lt_norm, uint16_t buttons, InputState* out_state);
void input_set_state_for_test(const InputState* state);

#ifdef __cplusplus
}
#endif
