#include "runtime/input.h"
#include "runtime/gl_shim.h"
#include <mmsystem.h>
#include <algorithm>
#include <math.h>
#include <stdio.h>
#include <string.h>

namespace {

/* Minimal XInput structs/constants so we have zero link-time DLL dependency */
struct XINPUT_GAMEPAD_COMPAT {
    WORD  wButtons;
    BYTE  bLeftTrigger;
    BYTE  bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
};

struct XINPUT_STATE_COMPAT {
    DWORD dwPacketNumber;
    XINPUT_GAMEPAD_COMPAT Gamepad;
};

struct XINPUT_VIBRATION_COMPAT {
    WORD wLeftMotorSpeed;
    WORD wRightMotorSpeed;
};

struct XINPUT_CAPABILITIES_COMPAT {
    BYTE Type;
    BYTE SubType;
    WORD Flags;
    XINPUT_GAMEPAD_COMPAT Gamepad;
    XINPUT_VIBRATION_COMPAT Vibration;
};

typedef DWORD (WINAPI *PFN_XInputGetState)(DWORD dwUserIndex, XINPUT_STATE_COMPAT* pState);
typedef DWORD (WINAPI *PFN_XInputSetState)(DWORD dwUserIndex, XINPUT_VIBRATION_COMPAT* pVibration);
typedef DWORD (WINAPI *PFN_XInputGetCapabilities)(DWORD dwUserIndex, DWORD dwFlags, XINPUT_CAPABILITIES_COMPAT* pCapabilities);

constexpr BYTE XINPUT_DEVSUBTYPE_WHEEL_COMPAT = 0x02u;

constexpr WORD XBTN_DPAD_LEFT  = 0x0004u;
constexpr WORD XBTN_DPAD_RIGHT = 0x0008u;
constexpr WORD XBTN_START      = 0x0010u;
constexpr WORD XBTN_BACK       = 0x0020u;
constexpr WORD XBTN_LB         = 0x0100u;
constexpr WORD XBTN_RB         = 0x0200u;
constexpr WORD XBTN_A          = 0x1000u;
constexpr WORD XBTN_B          = 0x2000u;
constexpr WORD XBTN_X          = 0x4000u;
constexpr WORD XBTN_Y          = 0x8000u;

PFN_XInputGetState g_pfnXInputGetState = nullptr;
PFN_XInputSetState g_pfnXInputSetState = nullptr;
PFN_XInputGetCapabilities g_pfnXInputGetCapabilities = nullptr;
bool g_xinput_probed = false;

float g_deadzone = 0.15f;
int g_rumble_enabled = 1;
WheelConfig g_wheel_cfg = { 0.01f, 1.0f, 1, 0.70f, WHEEL_AXIS_AUTO, WHEEL_AXIS_AUTO, WHEEL_TRI_AUTO, WHEEL_TRI_AUTO, WHEEL_TRI_AUTO };

int g_xinput_slot = -1;
bool g_xinput_connected[4] = {};
bool g_xinput_is_wheel[4] = {};
uint32_t g_poll_tick = 0;
int g_hid_joy_id = -1;
JOYCAPSA g_hid_caps = {};
bool g_hid_initial_scan_done = false;
volatile LONG g_hid_rescan_requested = 0;
volatile LONG g_xinput_rescan_requested = 0;

uint32_t g_connect_rumble_frames = 0;
uint16_t g_last_rumble_l = 0;
uint16_t g_last_rumble_r = 0;

InputState g_state = {
    0x80u, /* steer center */
    0x10u, /* gas rest */
    0x10u, /* brake rest */
    1u,    /* gear 1 */
    0u, 0u, 0u, 0u, 0u, 0u,
    1u     /* free_play default on */
};

float g_steer_smooth = 0.0f;
bool g_prev_coin_key = false;
bool g_prev_gear_up = false;
bool g_prev_gear_dn = false;
int g_smoke_play = 0;

void probe_xinput() {
    if (g_xinput_probed) return;
    g_xinput_probed = true;
    HMODULE mod = LoadLibraryA("xinput1_4.dll");
    if (!mod) mod = LoadLibraryA("xinput1_3.dll");
    if (!mod) mod = LoadLibraryA("xinput9_1_0.dll");
    if (mod) {
        g_pfnXInputGetState = reinterpret_cast<PFN_XInputGetState>(GetProcAddress(mod, "XInputGetState"));
        g_pfnXInputSetState = reinterpret_cast<PFN_XInputSetState>(GetProcAddress(mod, "XInputSetState"));
        g_pfnXInputGetCapabilities = reinterpret_cast<PFN_XInputGetCapabilities>(GetProcAddress(mod, "XInputGetCapabilities"));
    }
}

bool key_down(int vk) {
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

float apply_stick_curve(float raw_norm, float dz) {
    float abs_v = fabsf(raw_norm);
    if (abs_v <= dz) return 0.0f;
    float denom = std::max(0.01f, 1.0f - dz);
    float mag = std::clamp((abs_v - dz) / denom, 0.0f, 1.0f);
    float curved = 0.75f * mag + 0.25f * mag * mag;
    return (raw_norm < 0.0f) ? -curved : curved;
}

float apply_wheel_linear(float raw_norm, float dz, float sens) {
    float abs_v = fabsf(raw_norm);
    if (abs_v <= dz) return 0.0f;
    float denom = std::max(0.01f, 1.0f - dz);
    float mag = std::clamp((abs_v - dz) / denom, 0.0f, 1.0f);
    return std::clamp(((raw_norm < 0.0f) ? -mag : mag) * std::clamp(sens, 0.5f, 4.0f), -1.0f, 1.0f);
}

float apply_trigger_dz(uint8_t raw) {
    if (raw <= 10u) return 0.0f;
    return (float)(raw - 10u) / 245.0f;
}

float norm_short_axis(SHORT val) {
    return std::clamp((float)val / 32767.0f, -1.0f, 1.0f);
}

float norm_winmm_axis(DWORD pos, DWORD min_v, DWORD max_v) {
    if (max_v <= min_v) return 0.0f;
    float center = 0.5f * ((float)min_v + (float)max_v);
    float half = 0.5f * ((float)max_v - (float)min_v);
    if (half < 1.0f) return 0.0f;
    return std::clamp(((float)pos - center) / half, -1.0f, 1.0f);
}

uint8_t steer_to_jvs(float s) {
    float c = std::clamp(s, -1.0f, 1.0f);
    if (fabsf(c) < 0.0005f) return 0x80u;
    float mag = 5.0f + fabsf(c) * 83.0f;
    int v = (c > 0.0f) ? (int)(128.0f + mag + 0.5f) : (int)(128.0f - mag - 0.5f);
    return (uint8_t)std::clamp(v, 0x28, 0xD8);
}

uint8_t pedal_to_jvs(float p) {
    float c = std::clamp(p, 0.0f, 1.0f);
    return (uint8_t)(0x10 + (int)(c * (float)(0xF0 - 0x10) + 0.5f));
}

bool xinput_has_activity(const XINPUT_STATE_COMPAT& xs) {
    if (xs.Gamepad.wButtons != 0u) return true;
    if (xs.Gamepad.bRightTrigger > 20u || xs.Gamepad.bLeftTrigger > 20u) return true;
    if (fabsf(norm_short_axis(xs.Gamepad.sThumbLX)) > g_deadzone + 0.05f) return true;
    return false;
}

void send_xinput_rumble(int slot, uint16_t left_speed, uint16_t right_speed) {
    if (!g_pfnXInputSetState || slot < 0 || slot >= 4) return;
    if (left_speed == g_last_rumble_l && right_speed == g_last_rumble_r) return;
    XINPUT_VIBRATION_COMPAT vib = { left_speed, right_speed };
    g_pfnXInputSetState((DWORD)slot, &vib);
    g_last_rumble_l = left_speed;
    g_last_rumble_r = right_speed;
}

void extract_xbox_inputs(float lx_norm, float rt_norm, float lt_norm, uint16_t b,
                         float* analog_steer, float* digital_steer,
                         float* gas_f, float* brake_f,
                         bool* start_dn, bool* view_dn, bool* coin_dn,
                         bool* gear_up_dn, bool* gear_dn_dn) {
    float curved_lx = apply_stick_curve(lx_norm, g_deadzone);
    if (fabsf(curved_lx) > fabsf(*analog_steer)) {
        *analog_steer = curved_lx;
    }

    float rt = std::clamp(rt_norm, 0.0f, 1.0f);
    float lt = std::clamp(lt_norm, 0.0f, 1.0f);
    if (rt > *gas_f) *gas_f = rt;
    if (lt > *brake_f) *brake_f = lt;

    if (b & XBTN_A)          *gas_f = 1.0f;
    if (b & (XBTN_B | XBTN_X)) *brake_f = 1.0f;
    if (b & XBTN_START)      *start_dn = true;
    if (b & XBTN_Y)          *view_dn = true;
    if (b & XBTN_BACK)       *coin_dn = true;
    if (b & XBTN_RB)         *gear_up_dn = true;
    if (b & XBTN_LB)         *gear_dn_dn = true;
    if (b & XBTN_DPAD_LEFT)  *digital_steer -= 1.0f;
    if (b & XBTN_DPAD_RIGHT) *digital_steer += 1.0f;
}

} // namespace

void input_set_free_play(int enabled) {
    g_state.free_play = enabled ? 1u : 0u;
}

void input_set_smoke_play(int enabled) {
    g_smoke_play = enabled ? 1 : 0;
}

void input_configure(float deadzone, int rumble_enabled) {
    g_deadzone = std::clamp(deadzone, 0.02f, 0.45f);
    g_rumble_enabled = rumble_enabled ? 1 : 0;
    if (!g_rumble_enabled && g_xinput_slot >= 0) {
        send_xinput_rumble(g_xinput_slot, 0u, 0u);
    }
}

void input_configure_wheel(const WheelConfig* cfg) {
    if (cfg) {
        g_wheel_cfg = *cfg;
    } else {
        wheel_dinput_default_config(&g_wheel_cfg);
    }
    wheel_dinput_configure(&g_wheel_cfg);
}

void input_notify_device_change(void) {
    InterlockedExchange(&g_hid_rescan_requested, 1);
    InterlockedExchange(&g_xinput_rescan_requested, 1);
    wheel_dinput_notify_device_change();
}

int input_get_gamepad_label(char* out_buf, size_t cap) {
    if (wheel_dinput_get_label(out_buf, cap)) {
        return 1;
    }
    if (!out_buf || cap == 0u) {
        return (g_xinput_slot >= 0 || g_hid_joy_id >= 0) ? 1 : 0;
    }
    if (g_xinput_slot >= 0) {
        snprintf(out_buf, cap, g_xinput_is_wheel[g_xinput_slot] ? "Xbox Wheel #%d" : "Xbox Pad #%d",
                 g_xinput_slot + 1);
        return 1;
    }
    if (g_hid_joy_id >= 0) {
        snprintf(out_buf, cap, "HID Gamepad #%d", g_hid_joy_id + 1);
        return 1;
    }
    snprintf(out_buf, cap, "Keyboard");
    return 0;
}

void input_shutdown(void) {
    wheel_dinput_shutdown();
    if (g_pfnXInputSetState) {
        XINPUT_VIBRATION_COMPAT zero = { 0u, 0u };
        for (DWORD slot = 0; slot < 4; ++slot) {
            if (g_xinput_connected[slot]) {
                g_pfnXInputSetState(slot, &zero);
            }
        }
    }
    g_last_rumble_l = 0u;
    g_last_rumble_r = 0u;
    g_connect_rumble_frames = 0u;
}

void input_apply_xbox_state(float lx_norm, float rt_norm, float lt_norm, uint16_t buttons, InputState* out_state) {
    if (!out_state) return;

    float analog_steer = 0.0f;
    float digital_steer = 0.0f;
    float gas_f = 0.0f;
    float brake_f = 0.0f;
    bool start_dn = false;
    bool view_dn = false;
    bool coin_dn = false;
    bool gear_up_dn = false;
    bool gear_dn_dn = false;

    extract_xbox_inputs(lx_norm, rt_norm, lt_norm, buttons,
                        &analog_steer, &digital_steer,
                        &gas_f, &brake_f,
                        &start_dn, &view_dn, &coin_dn,
                        &gear_up_dn, &gear_dn_dn);

    float steer_final = (fabsf(analog_steer) > 0.0f) ? analog_steer : std::clamp(digital_steer, -1.0f, 1.0f);
    out_state->steer = steer_to_jvs(steer_final);
    out_state->gas   = pedal_to_jvs(gas_f);
    out_state->brake = pedal_to_jvs(brake_f);

    if (out_state->gear < 1u || out_state->gear > 4u) out_state->gear = 1u;
    if (gear_up_dn && out_state->gear < 4u) out_state->gear++;
    if (gear_dn_dn && out_state->gear > 1u) out_state->gear--;

    out_state->start      = start_dn ? 1u : 0u;
    out_state->view       = view_dn ? 1u : 0u;
    out_state->service    = 0u;
    out_state->test       = 0u;
    out_state->credit_btn = coin_dn ? 1u : 0u;
    out_state->coin_pulse = coin_dn ? 1u : 0u;
}

void input_set_state_for_test(const InputState* state) {
    if (state) {
        g_state = *state;
    }
}

void input_poll(HWND focus_wnd) {
    probe_xinput();

    bool active = true;
    if (focus_wnd != nullptr) {
        HWND fg = GetForegroundWindow();
        active = (fg == focus_wnd) && !IsIconic(focus_wnd);
    }

    float digital_steer = 0.0f;
    float analog_steer = 0.0f;
    float gas_f = 0.0f;
    float brake_f = 0.0f;
    bool start_dn = false;
    bool view_dn = false;
    bool coin_dn = false;
    bool service_dn = false;
    bool test_dn = false;
    bool gear_up_dn = false;
    bool gear_dn_dn = false;

    if (active) {
        if (key_down('A') || key_down(VK_LEFT))  digital_steer -= 1.0f;
        if (key_down('D') || key_down(VK_RIGHT)) digital_steer += 1.0f;
        if (key_down('W') || key_down(VK_UP))    gas_f = 1.0f;
        if (key_down('S') || key_down(VK_DOWN))  brake_f = 1.0f;

        start_dn   = key_down(VK_RETURN) || key_down(VK_SPACE);
        view_dn    = key_down('V');
        coin_dn    = key_down('5') || key_down('C');
        service_dn = key_down('6');
        test_dn    = key_down(VK_F2);
        gear_up_dn = key_down('E');
        gear_dn_dn = key_down('Q');

        if (key_down('1')) g_state.gear = 1;
        if (key_down('2')) g_state.gear = 2;
        if (key_down('3')) g_state.gear = 3;
        if (key_down('4')) g_state.gear = 4;
    }

    /* DirectInput 8 Steering Wheels, Pedals & Shifters (PC & Thrustmaster) */
    WheelMappedInput wmap = {};
    wheel_dinput_poll(focus_wnd, active ? 1 : 0, &wmap);

    /* Multi-slot XInput polling: poll connected slots every frame, probe disconnected slots gently */
    bool force_xinput_probe = (g_poll_tick == 0u) || (InterlockedExchange(&g_xinput_rescan_requested, 0) != 0);
    XINPUT_STATE_COMPAT slot_states[4] = {};
    if (g_pfnXInputGetState) {
        for (int slot = 0; slot < 4; ++slot) {
            bool should_probe = g_xinput_connected[slot] || force_xinput_probe ||
                                ((g_poll_tick % 60u) == 0u && ((g_poll_tick / 60u) % 4u) == (uint32_t)slot);
            if (!should_probe) continue;

            DWORD res = g_pfnXInputGetState((DWORD)slot, &slot_states[slot]);
            if (res == ERROR_SUCCESS) {
                if (!g_xinput_connected[slot]) {
                    g_xinput_connected[slot] = true;
                    g_xinput_is_wheel[slot] = false;
                    if (g_pfnXInputGetCapabilities) {
                        XINPUT_CAPABILITIES_COMPAT caps = {};
                        if (g_pfnXInputGetCapabilities((DWORD)slot, 0u, &caps) == ERROR_SUCCESS) {
                            g_xinput_is_wheel[slot] = (caps.SubType == XINPUT_DEVSUBTYPE_WHEEL_COMPAT);
                        }
                    }
                    fprintf(stderr, "[INPUT] %s connected (XInput slot %d)\n",
                            g_xinput_is_wheel[slot] ? "Xbox wheel" : "Xbox controller", slot + 1);
                    if (g_xinput_slot < 0) {
                        g_xinput_slot = slot;
                        g_connect_rumble_frames = 8u;
                    }
                }
            } else if (g_xinput_connected[slot]) {
                g_xinput_connected[slot] = false;
                g_xinput_is_wheel[slot] = false;
                fprintf(stderr, "[INPUT] Xbox controller disconnected (XInput slot %d)\n", slot + 1);
                if (g_xinput_slot == slot) {
                    g_last_rumble_l = 0u;
                    g_last_rumble_r = 0u;
                    g_xinput_slot = -1;
                    for (int s = 0; s < 4; ++s) {
                        if (g_xinput_connected[s]) {
                            g_xinput_slot = s;
                            break;
                        }
                    }
                }
            }
        }

        /* Switch active slot if current slot is idle and another connected slot has input */
        if (active && g_xinput_slot >= 0 && !xinput_has_activity(slot_states[g_xinput_slot])) {
            for (int s = 0; s < 4; ++s) {
                if (s != g_xinput_slot && g_xinput_connected[s] && xinput_has_activity(slot_states[s])) {
                    send_xinput_rumble(g_xinput_slot, 0u, 0u);
                    g_xinput_slot = s;
                    break;
                }
            }
        }

        if (active && g_xinput_slot >= 0 && g_xinput_connected[g_xinput_slot]) {
            const XINPUT_GAMEPAD_COMPAT& gp = slot_states[g_xinput_slot].Gamepad;
            float raw_lx = norm_short_axis(gp.sThumbLX);
            extract_xbox_inputs(g_xinput_is_wheel[g_xinput_slot] ? 0.0f : raw_lx,
                                apply_trigger_dz(gp.bRightTrigger),
                                apply_trigger_dz(gp.bLeftTrigger),
                                gp.wButtons,
                                &analog_steer, &digital_steer,
                                &gas_f, &brake_f,
                                &start_dn, &view_dn, &coin_dn,
                                &gear_up_dn, &gear_dn_dn);
            if (g_xinput_is_wheel[g_xinput_slot]) {
                float ws = apply_wheel_linear(raw_lx, g_wheel_cfg.deadzone, g_wheel_cfg.sensitivity);
                if (fabsf(ws) > fabsf(analog_steer)) {
                    analog_steer = ws;
                }
            }
        }
    }

    if (active && wmap.connected) {
        if (fabsf(wmap.steer) > fabsf(analog_steer)) {
            analog_steer = wmap.steer;
        }
        digital_steer += wmap.pov_steer;
        if (wmap.gas > gas_f) gas_f = wmap.gas;
        if (wmap.brake > brake_f) brake_f = wmap.brake;
        if (wmap.start)     start_dn = true;
        if (wmap.view)      view_dn = true;
        if (wmap.coin)      coin_dn = true;
        if (wmap.gear_up)   gear_up_dn = true;
        if (wmap.gear_down) gear_dn_dn = true;
        if (wmap.direct_gear >= 1u && wmap.direct_gear <= 4u) {
            g_state.gear = wmap.direct_gear;
        }
    }

    /* WinMM joyGetPosEx HID/DirectInput fallback when neither DirectInput wheel nor XInput is active */
    if (!wmap.connected && g_xinput_slot < 0) {
        bool do_hid_scan = !g_hid_initial_scan_done || (InterlockedExchange(&g_hid_rescan_requested, 0) != 0);
        if (g_hid_joy_id < 0 && do_hid_scan) {
            g_hid_initial_scan_done = true;
            UINT max_devs = std::min<UINT>(16u, joyGetNumDevs());
            for (UINT id = 0; id < max_devs; ++id) {
                JOYINFOEX ji = {};
                ji.dwSize = sizeof(ji);
                ji.dwFlags = JOY_RETURNALL;
                if (joyGetPosEx(id, &ji) == JOYERR_NOERROR) {
                    if (joyGetDevCapsA(id, &g_hid_caps, sizeof(g_hid_caps)) == JOYERR_NOERROR) {
                        g_hid_joy_id = (int)id;
                        fprintf(stderr, "[INPUT] HID gamepad connected (WinMM id %d)\n", g_hid_joy_id + 1);
                        break;
                    }
                }
            }
        } else if (do_hid_scan) {
            g_hid_initial_scan_done = true;
        }

        if (g_hid_joy_id >= 0) {
            JOYINFOEX ji = {};
            ji.dwSize = sizeof(ji);
            ji.dwFlags = JOY_RETURNALL;
            if (joyGetPosEx((UINT)g_hid_joy_id, &ji) != JOYERR_NOERROR) {
                fprintf(stderr, "[INPUT] HID gamepad disconnected (WinMM id %d)\n", g_hid_joy_id + 1);
                g_hid_joy_id = -1;
            } else if (active) {
                float lx_raw = norm_winmm_axis(ji.dwXpos, g_hid_caps.wXmin, g_hid_caps.wXmax);
                float curved = apply_stick_curve(lx_raw, g_deadzone);
                if (fabsf(curved) > fabsf(analog_steer)) analog_steer = curved;

                if (g_hid_caps.wCaps & JOYCAPS_HASZ) {
                    float z = norm_winmm_axis(ji.dwZpos, g_hid_caps.wZmin, g_hid_caps.wZmax);
                    if (z < -0.05f && (-z) > gas_f) gas_f = std::clamp(-z, 0.0f, 1.0f);
                    if (z >  0.05f && z > brake_f) brake_f = std::clamp(z, 0.0f, 1.0f);
                }

                DWORD btns = ji.dwButtons;
                if (btns & 0x01u) gas_f = 1.0f;           /* Button 1 / A */
                if (btns & 0x06u) brake_f = 1.0f;         /* Button 2,3 / B,X */
                if (btns & 0x08u) view_dn = true;         /* Button 4 / Y */
                if (btns & 0x10u) gear_dn_dn = true;      /* Button 5 / LB */
                if (btns & 0x20u) gear_up_dn = true;      /* Button 6 / RB */
                if (btns & 0x40u) coin_dn = true;         /* Button 7 / Back */
                if (btns & 0x80u) start_dn = true;        /* Button 8 / Start */

                if (ji.dwPOV != JOY_POVCENTERED) {
                    if (ji.dwPOV >= 22500u && ji.dwPOV <= 31500u) digital_steer -= 1.0f;
                    else if (ji.dwPOV >= 4500u && ji.dwPOV <= 13500u) digital_steer += 1.0f;
                }
            }
        }
    }

    digital_steer = std::clamp(digital_steer, -1.0f, 1.0f);

    /* Direct analog steering bypasses keyboard smoothing ramp */
    float steer_final = 0.0f;
    if (fabsf(analog_steer) > 0.0f) {
        steer_final = analog_steer;
        g_steer_smooth = steer_final;
    } else {
        g_steer_smooth += (digital_steer - g_steer_smooth) * 0.35f;
        if (fabsf(digital_steer) < 0.01f && fabsf(g_steer_smooth) < 0.02f) g_steer_smooth = 0.0f;
        steer_final = g_steer_smooth;
    }

    g_state.steer = steer_to_jvs(steer_final);
    g_state.gas   = pedal_to_jvs(gas_f);
    g_state.brake = pedal_to_jvs(brake_f);

    if (gear_up_dn && !g_prev_gear_up && g_state.gear < 4) g_state.gear++;
    if (gear_dn_dn && !g_prev_gear_dn && g_state.gear > 1) g_state.gear--;
    g_prev_gear_up = gear_up_dn;
    g_prev_gear_dn = gear_dn_dn;

    if (coin_dn && !g_prev_coin_key) g_state.coin_pulse = 1u;
    g_prev_coin_key = coin_dn;

    g_state.start   = start_dn ? 1u : 0u;
    g_state.view    = view_dn ? 1u : 0u;
    g_state.service = service_dn ? 1u : 0u;
    g_state.test    = test_dn ? 1u : 0u;
    g_state.credit_btn = coin_dn ? 1u : 0u;

    /* Scripted end-to-end soak test driver when --smoke-play is enabled */
    if (g_smoke_play) {
        uint64_t fc = gl_shim_get_frame_count();
        float sm_steer = 0.0f;
        float sm_gas = 0.0f;
        float sm_brake = 0.0f;
        uint8_t sm_start = 0u;
        uint8_t sm_view = 0u;
        uint8_t sm_gear = g_state.gear ? g_state.gear : 1u;

        if (fc >= 800u && fc < 1550u) {
            /* Advance through Title -> Start -> Driver -> Car -> AT/MT -> Mode -> Music with rising-edge taps */
            if ((fc >= 805u && fc < 820u) || (fc >= 855u && fc < 870u)) {
                sm_start = 1u;
            }
            uint64_t phase = (fc - 800u) % 90u;
            if (fc >= 880u && phase >= 40u && phase < 55u) {
                sm_gas = 1.0f;
            }
            if (fc >= 1000u && fc < 1020u) {
                sm_steer = 0.65f;
            } else if (fc >= 1180u && fc < 1200u) {
                sm_steer = -0.60f;
            }
        } else if (fc >= 1550u) {
            /* Live 3D Stage 1 Sunny Beach racing: full throttle + gentle steering sweeps */
            sm_gas = 1.0f;
            uint64_t cycle = (fc - 1550u) % 240u;
            if (cycle >= 60u && cycle < 110u)       sm_steer =  0.45f;
            else if (cycle >= 130u && cycle < 180u) sm_steer = -0.45f;
            else if (cycle >= 195u && cycle < 210u) { sm_brake = 0.50f; sm_gas = 0.40f; }
            if (fc == 1620u || fc == 1880u) sm_gear = 2u;
            if (fc == 1720u || fc == 1980u) sm_gear = 3u;
            if (fc == 2100u) sm_gear = 4u;
            if (fc == 1760u || fc == 2120u) sm_view = 1u;
        }

        g_state.steer = steer_to_jvs(sm_steer);
        g_state.gas   = pedal_to_jvs(sm_gas);
        g_state.brake = pedal_to_jvs(sm_brake);
        g_state.start = sm_start;
        g_state.view  = sm_view;
        g_state.gear  = sm_gear;
    }

    /* Update Xbox vibration only when motor speeds actually change */
    if (g_pfnXInputSetState && g_xinput_slot >= 0 && g_xinput_connected[g_xinput_slot]) {
        uint16_t target_l = 0u;
        uint16_t target_r = 0u;
        if (g_rumble_enabled && active) {
            if (g_connect_rumble_frames > 0u) {
                g_connect_rumble_frames--;
                target_l = 14000u;
                target_r = 14000u;
            } else {
                if (brake_f > 0.65f) {
                    float t = (brake_f - 0.65f) / 0.35f;
                    target_r = (uint16_t)(std::clamp(t, 0.0f, 1.0f) * 12000.0f);
                }
                if (gas_f > 0.5f && fabsf(steer_final) > 0.80f) {
                    float t = (fabsf(steer_final) - 0.80f) / 0.20f;
                    target_l = (uint16_t)(std::clamp(t, 0.0f, 1.0f) * 10000.0f);
                }
            }
        }
        send_xinput_rumble(g_xinput_slot, target_l, target_r);
    }

    if (wmap.connected) {
        wheel_dinput_update_ffb(steer_final, gas_f, brake_f, active ? 1 : 0);
    }

    g_poll_tick++;
}

const InputState* input_get_state(void) {
    return &g_state;
}

void input_consume_coin_pulse(void) {
    g_state.coin_pulse = 0u;
}
