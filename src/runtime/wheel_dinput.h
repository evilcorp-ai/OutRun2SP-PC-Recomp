#pragma once
#include <stddef.h>
#include <stdint.h>
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum WheelAxisId {
    WHEEL_AXIS_AUTO = 0,
    WHEEL_AXIS_X,
    WHEEL_AXIS_Y,
    WHEEL_AXIS_Z,
    WHEEL_AXIS_RX,
    WHEEL_AXIS_RY,
    WHEEL_AXIS_RZ,
    WHEEL_AXIS_SLIDER0,
    WHEEL_AXIS_SLIDER1
} WheelAxisId;

typedef enum WheelTriState {
    WHEEL_TRI_AUTO = -1,
    WHEEL_TRI_OFF  = 0,
    WHEEL_TRI_ON   = 1
} WheelTriState;

typedef struct WheelConfig {
    float deadzone;
    float sensitivity;
    int ffb_enabled;
    float ffb_strength;
    WheelAxisId gas_axis;
    WheelAxisId brake_axis;
    WheelTriState invert_gas;
    WheelTriState invert_brake;
    WheelTriState combined_pedals;
} WheelConfig;

typedef struct WheelRawSnapshot {
    int32_t lX;
    int32_t lY;
    int32_t lZ;
    int32_t lRx;
    int32_t lRy;
    int32_t lRz;
    int32_t slider0;
    int32_t slider1;
    uint32_t pov;
    uint32_t buttons_mask;
    int has_separate_pedals_dev;
    int32_t ped_lX;
    int32_t ped_lY;
    int32_t ped_lZ;
    int32_t ped_lRz;
    int32_t ped_slider0;
    uint32_t shifter_buttons_mask;
} WheelRawSnapshot;

typedef struct WheelRestCalibration {
    int valid;
    int has_rz;
    int combined_detected;
    int invert_gas_detected;
    int invert_brake_detected;
    WheelAxisId resolved_gas_axis;
    WheelAxisId resolved_brake_axis;
    int ped_invert_gas_detected;
    int ped_invert_brake_detected;
    WheelAxisId ped_gas_axis;
    WheelAxisId ped_brake_axis;
} WheelRestCalibration;

typedef struct WheelMappedInput {
    int connected;
    float steer;
    float gas;
    float brake;
    uint8_t start;
    uint8_t view;
    uint8_t coin;
    uint8_t gear_up;
    uint8_t gear_down;
    uint8_t direct_gear;
    float pov_steer;
} WheelMappedInput;

void wheel_dinput_default_config(WheelConfig* out_cfg);
WheelAxisId wheel_dinput_parse_axis(const char* name);
WheelTriState wheel_dinput_parse_tristate(const char* val);
void wheel_dinput_configure(const WheelConfig* cfg);
void wheel_dinput_calibrate_rest(const WheelRawSnapshot* rest, int has_rz_axis, int is_thrustmaster, WheelRestCalibration* out_cal);
void wheel_dinput_map_state(const WheelRawSnapshot* raw, const WheelRestCalibration* cal, const WheelConfig* cfg, WheelMappedInput* out);
int  wheel_dinput_poll(HWND hwnd, int window_active, WheelMappedInput* out);
void wheel_dinput_notify_device_change(void);
void wheel_dinput_update_ffb(float steer_norm, float gas_norm, float brake_norm, int window_active);
int  wheel_dinput_get_label(char* out_buf, size_t cap);
void wheel_dinput_shutdown(void);

#ifdef __cplusplus
}
#endif
