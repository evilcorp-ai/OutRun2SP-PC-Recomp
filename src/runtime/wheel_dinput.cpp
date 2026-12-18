#define DIRECTINPUT_VERSION 0x0800
#include "runtime/wheel_dinput.h"

#include <dinput.h>
#include <algorithm>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

namespace {

constexpr uint16_t kVidThrustmaster = 0x044Fu;

bool contains_ci(const char* haystack, const char* needle) {
    if (!haystack || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    for (const char* p = haystack; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

bool equals_ci(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

bool is_thrustmaster_wheel_pid(uint16_t pid) {
    switch (pid) {
    case 0xB67Fu: /* TMX */
    case 0xB669u: /* TX Racing Wheel */
    case 0xB664u: /* TX Ferrari 458 Italia */
    case 0xB692u: /* TS-XW Racer */
    case 0xB69Bu: /* T128 Xbox */
    case 0xB69Au: /* T128 PS/PC */
    case 0xB696u: /* T248 PS/PC */
    case 0xB697u: /* T248 Xbox */
    case 0xB677u: /* T150 */
    case 0xB66Eu: /* T300RS */
    case 0xB66Fu: /* T300RS GT */
    case 0xB65Eu: /* T500RS */
    case 0xB689u: /* TS-PC Racer */
    case 0xB681u: /* T-GT / T-GT II */
    case 0xB699u: /* T818 */
    case 0xB66Au: /* T80 */
    case 0xB671u: /* Ferrari 458 Spider (PC HID fallback) */
    case 0xB670u: /* T80 Ferrari 488 GTB */
        return true;
    default:
        return false;
    }
}

bool is_standalone_pedals(uint16_t vid, uint16_t pid, const char* name) {
    if (vid == kVidThrustmaster && (pid == 0xB679u || pid == 0xB678u)) {
        return true; /* T-LCM / T-RJ12 USB Adapter */
    }
    if (contains_ci(name, "pedal") || contains_ci(name, "t-lcm") || contains_ci(name, "rj12")) {
        return true;
    }
    return false;
}

bool is_standalone_shifter(uint16_t vid, uint16_t pid, const char* name) {
    if (vid == kVidThrustmaster && (pid == 0xB660u || pid == 0xB68Cu)) {
        return true; /* TH8A / TH8S */
    }
    if (contains_ci(name, "th8") || contains_ci(name, "shifter")) {
        return true;
    }
    return false;
}

bool is_wheel_device(const DIDEVICEINSTANCEA* inst, uint16_t vid, uint16_t pid) {
    const char* name = inst->tszProductName;
    if (is_standalone_pedals(vid, pid, name) || is_standalone_shifter(vid, pid, name)) {
        return false;
    }
    if (contains_ci(name, "xbox") &&
        !contains_ci(name, "wheel") &&
        !contains_ci(name, "racing") &&
        !contains_ci(name, "thrustmaster") &&
        !contains_ci(name, "ferrari") &&
        !contains_ci(name, "tmx") &&
        !contains_ci(name, "tx") &&
        !contains_ci(name, "ts-xw") &&
        !contains_ci(name, "t128") &&
        !contains_ci(name, "t248")) {
        return false;
    }
    if (vid == kVidThrustmaster && (is_thrustmaster_wheel_pid(pid) || contains_ci(name, "thrustmaster"))) {
        return true;
    }
    DWORD dev_type = GET_DIDEVICE_TYPE(inst->dwDevType);
    if (dev_type == DI8DEVTYPE_DRIVING) {
        return true;
    }
    static const char* kWheelKeywords[] = {
        "wheel", "racing", "thrustmaster", "t150", "t300", "t248", "t128",
        "tmx", "tx ", "ts-xw", "ts-pc", "t500", "t80", "t818", "t-gt",
        "ferrari", "g29", "g920", "g923", "fanatec", "moza"
    };
    for (const char* kw : kWheelKeywords) {
        if (contains_ci(name, kw)) return true;
    }
    return false;
}

int32_t read_axis_value(const WheelRawSnapshot* raw, WheelAxisId axis) {
    switch (axis) {
    case WHEEL_AXIS_X:       return raw->lX;
    case WHEEL_AXIS_Y:       return raw->lY;
    case WHEEL_AXIS_Z:       return raw->lZ;
    case WHEEL_AXIS_RX:      return raw->lRx;
    case WHEEL_AXIS_RY:      return raw->lRy;
    case WHEEL_AXIS_RZ:      return raw->lRz;
    case WHEEL_AXIS_SLIDER0: return raw->slider0;
    case WHEEL_AXIS_SLIDER1: return raw->slider1;
    default:                 return raw->lY;
    }
}

int32_t read_ped_axis_value(const WheelRawSnapshot* raw, WheelAxisId axis) {
    switch (axis) {
    case WHEEL_AXIS_X:       return raw->ped_lX;
    case WHEEL_AXIS_Y:       return raw->ped_lY;
    case WHEEL_AXIS_Z:       return raw->ped_lZ;
    case WHEEL_AXIS_RZ:      return raw->ped_lRz;
    case WHEEL_AXIS_SLIDER0: return raw->ped_slider0;
    default:                 return raw->ped_lY;
    }
}

int detect_invert_from_rest(int32_t rest_val, int default_invert) {
    if (rest_val > 45000) return 1;
    if (rest_val < 20000) return 0;
    return default_invert;
}

float normalize_pedal_value(int32_t raw_val, int invert) {
    float v = std::clamp((float)raw_val / 65535.0f, 0.0f, 1.0f);
    if (invert) v = 1.0f - v;
    if (v <= 0.02f) return 0.0f;
    return std::clamp((v - 0.02f) / 0.98f, 0.0f, 1.0f);
}

const char* axis_id_name(WheelAxisId ax) {
    switch (ax) {
    case WHEEL_AXIS_X:       return "X";
    case WHEEL_AXIS_Y:       return "Y";
    case WHEEL_AXIS_Z:       return "Z";
    case WHEEL_AXIS_RX:      return "RX";
    case WHEEL_AXIS_RY:      return "RY";
    case WHEEL_AXIS_RZ:      return "RZ";
    case WHEEL_AXIS_SLIDER0: return "SLIDER0";
    case WHEEL_AXIS_SLIDER1: return "SLIDER1";
    default:                 return "AUTO";
    }
}

struct DiDeviceSlot {
    IDirectInputDevice8A* dev = nullptr;
    GUID guid = {};
    uint16_t vid = 0;
    uint16_t pid = 0;
    char name[128] = {};
    bool has_rz = false;
    bool has_ffb = false;
    bool is_thrustmaster = false;
    int fail_streak = 0;
};

struct AxisProbeCtx {
    bool has_rz = false;
};

BOOL CALLBACK enum_axes_cb(const DIDEVICEOBJECTINSTANCEA* obj, void* user) {
    AxisProbeCtx* probe = reinterpret_cast<AxisProbeCtx*>(user);
    if (obj && obj->guidType == GUID_RzAxis) {
        probe->has_rz = true;
    }
    return DIENUM_CONTINUE;
}

IDirectInput8A* g_di = nullptr;
bool g_di_init_failed = false;

DiDeviceSlot g_wheel;
DiDeviceSlot g_pedals;
DiDeviceSlot g_shifter;

IDirectInputEffect* g_ffb_spring = nullptr;
IDirectInputEffect* g_ffb_const = nullptr;
LONG g_last_spring_coeff = -1;
LONG g_last_const_mag = 0;
uint32_t g_ffb_tick = 0;

WheelConfig g_cfg = {};
bool g_cfg_initialized = false;
WheelRestCalibration g_cal = {};
uint32_t g_scan_tick = 0;
bool g_initial_scan_done = false;
volatile LONG g_rescan_requested = 0;
uint32_t g_last_scan_tick = 0;

void ensure_cfg_initialized() {
    if (!g_cfg_initialized) {
        wheel_dinput_default_config(&g_cfg);
        g_cfg_initialized = true;
    }
}

void release_ffb_effects() {
    if (g_ffb_spring) {
        g_ffb_spring->Stop();
        g_ffb_spring->Release();
        g_ffb_spring = nullptr;
    }
    if (g_ffb_const) {
        g_ffb_const->Stop();
        g_ffb_const->Release();
        g_ffb_const = nullptr;
    }
    g_last_spring_coeff = -1;
    g_last_const_mag = 0;
}

void close_slot(DiDeviceSlot* slot, bool restore_autocenter) {
    if (!slot || !slot->dev) return;
    if (restore_autocenter && slot->has_ffb) {
        DIPROPDWORD dp = {};
        dp.diph.dwSize = sizeof(dp);
        dp.diph.dwHeaderSize = sizeof(DIPROPHEADER);
        dp.diph.dwObj = 0;
        dp.diph.dwHow = DIPH_DEVICE;
        dp.dwData = DIPROPAUTOCENTER_ON;
        slot->dev->SetProperty(DIPROP_AUTOCENTER, &dp.diph);
    }
    slot->dev->Unacquire();
    slot->dev->Release();
    *slot = DiDeviceSlot{};
}

void setup_ffb_effects(DiDeviceSlot* wheel) {
    release_ffb_effects();
    if (!wheel || !wheel->dev || !wheel->has_ffb) return;

    DIPROPDWORD dp = {};
    dp.diph.dwSize = sizeof(dp);
    dp.diph.dwHeaderSize = sizeof(DIPROPHEADER);
    dp.diph.dwObj = 0;
    dp.diph.dwHow = DIPH_DEVICE;
    dp.dwData = DIPROPAUTOCENTER_OFF;
    wheel->dev->SetProperty(DIPROP_AUTOCENTER, &dp.diph);

    DWORD axis_x = DIJOFS_X;
    LONG dir_x = 0;

    /* Self-centering spring effect */
    {
        DICONDITION cond = {};
        cond.lOffset = 0;
        cond.lPositiveCoefficient = 0;
        cond.lNegativeCoefficient = 0;
        cond.dwPositiveSaturation = DI_FFNOMINALMAX;
        cond.dwNegativeSaturation = DI_FFNOMINALMAX;
        cond.lDeadBand = 0;

        DIEFFECT eff = {};
        eff.dwSize = sizeof(eff);
        eff.dwFlags = DIEFF_CARTESIAN | DIEFF_OBJECTOFFSETS;
        eff.dwDuration = INFINITE;
        eff.dwSamplePeriod = 0;
        eff.dwGain = DI_FFNOMINALMAX;
        eff.dwTriggerButton = DIEB_NOTRIGGER;
        eff.dwTriggerRepeatInterval = 0;
        eff.cAxes = 1;
        eff.rgdwAxes = &axis_x;
        eff.rglDirection = &dir_x;
        eff.cbTypeSpecificParams = sizeof(cond);
        eff.lpvTypeSpecificParams = &cond;

        if (SUCCEEDED(wheel->dev->CreateEffect(GUID_Spring, &eff, &g_ffb_spring, nullptr)) && g_ffb_spring) {
            g_ffb_spring->Start(1, 0);
        } else if (g_ffb_spring) {
            g_ffb_spring->Release();
            g_ffb_spring = nullptr;
        }
    }

    /* Directional lateral load constant force effect */
    {
        DICONSTANTFORCE cf = {};
        cf.lMagnitude = 0;

        DIEFFECT eff = {};
        eff.dwSize = sizeof(eff);
        eff.dwFlags = DIEFF_CARTESIAN | DIEFF_OBJECTOFFSETS;
        eff.dwDuration = INFINITE;
        eff.dwSamplePeriod = 0;
        eff.dwGain = DI_FFNOMINALMAX;
        eff.dwTriggerButton = DIEB_NOTRIGGER;
        eff.dwTriggerRepeatInterval = 0;
        eff.cAxes = 1;
        eff.rgdwAxes = &axis_x;
        eff.rglDirection = &dir_x;
        eff.cbTypeSpecificParams = sizeof(cf);
        eff.lpvTypeSpecificParams = &cf;

        if (SUCCEEDED(wheel->dev->CreateEffect(GUID_ConstantForce, &eff, &g_ffb_const, nullptr)) && g_ffb_const) {
            g_ffb_const->Start(1, 0);
        } else if (g_ffb_const) {
            g_ffb_const->Release();
            g_ffb_const = nullptr;
        }
    }
}

bool open_di_slot(const DIDEVICEINSTANCEA* inst, HWND hwnd, bool want_ffb, DiDeviceSlot* out_slot) {
    if (!g_di || !inst || !out_slot) return false;
    IDirectInputDevice8A* dev = nullptr;
    if (FAILED(g_di->CreateDevice(inst->guidInstance, &dev, nullptr)) || !dev) {
        return false;
    }

    if (FAILED(dev->SetDataFormat(&c_dfDIJoystick2))) {
        dev->Release();
        return false;
    }

    DIPROPRANGE range = {};
    range.diph.dwSize = sizeof(range);
    range.diph.dwHeaderSize = sizeof(DIPROPHEADER);
    range.diph.dwObj = 0;
    range.diph.dwHow = DIPH_DEVICE;
    range.lMin = 0;
    range.lMax = 65535;
    dev->SetProperty(DIPROP_RANGE, &range.diph);

    DIDEVCAPS caps = {};
    caps.dwSize = sizeof(caps);
    dev->GetCapabilities(&caps);
    bool supports_ffb = want_ffb && ((caps.dwFlags & DIDC_FORCEFEEDBACK) != 0);

    bool excl_ok = false;
    if (supports_ffb && hwnd != nullptr) {
        if (SUCCEEDED(dev->SetCooperativeLevel(hwnd, DISCL_EXCLUSIVE | DISCL_BACKGROUND))) {
            excl_ok = true;
        }
    }
    if (!excl_ok) {
        supports_ffb = false;
        if (FAILED(dev->SetCooperativeLevel(hwnd, DISCL_NONEXCLUSIVE | DISCL_BACKGROUND))) {
            dev->Release();
            return false;
        }
    }

    AxisProbeCtx probe = {};
    dev->EnumObjects(enum_axes_cb, &probe, DIDFT_AXIS);
    dev->Acquire();

    *out_slot = DiDeviceSlot{};
    out_slot->dev = dev;
    out_slot->guid = inst->guidInstance;
    out_slot->vid = (uint16_t)(inst->guidProduct.Data1 & 0xFFFFu);
    out_slot->pid = (uint16_t)((inst->guidProduct.Data1 >> 16) & 0xFFFFu);
    snprintf(out_slot->name, sizeof(out_slot->name), "%s", inst->tszProductName);
    out_slot->has_rz = probe.has_rz;
    out_slot->has_ffb = supports_ffb;
    out_slot->is_thrustmaster = (out_slot->vid == kVidThrustmaster) || contains_ci(out_slot->name, "thrustmaster");
    return true;
}

void restart_ffb_if_wheel(const DiDeviceSlot* slot) {
    if (slot == &g_wheel && slot->dev && slot->has_ffb) {
        DIPROPDWORD dp = {};
        dp.diph.dwSize = sizeof(dp);
        dp.diph.dwHeaderSize = sizeof(DIPROPHEADER);
        dp.diph.dwObj = 0;
        dp.diph.dwHow = DIPH_DEVICE;
        dp.dwData = DIPROPAUTOCENTER_OFF;
        slot->dev->SetProperty(DIPROP_AUTOCENTER, &dp.diph);
        if (g_ffb_spring) g_ffb_spring->Start(1, 0);
        if (g_ffb_const)  g_ffb_const->Start(1, 0);
        g_last_spring_coeff = -1;
        g_last_const_mag = 0;
    }
}

bool poll_di_state(DiDeviceSlot* slot, DIJOYSTATE2* out_js) {
    if (!slot || !slot->dev || !out_js) return false;
    bool reacquired = false;
    HRESULT hr = slot->dev->Poll();
    if (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED) {
        hr = slot->dev->Acquire();
        if (SUCCEEDED(hr)) {
            reacquired = true;
            hr = slot->dev->Poll();
        }
    }
    if (FAILED(hr) && hr != DI_NOEFFECT) {
        slot->fail_streak++;
        return false;
    }
    hr = slot->dev->GetDeviceState(sizeof(DIJOYSTATE2), out_js);
    if (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED) {
        if (SUCCEEDED(slot->dev->Acquire())) {
            reacquired = true;
            hr = slot->dev->GetDeviceState(sizeof(DIJOYSTATE2), out_js);
        }
    }
    if (FAILED(hr)) {
        slot->fail_streak++;
        return false;
    }
    if (reacquired) {
        restart_ffb_if_wheel(slot);
    }
    slot->fail_streak = 0;
    return true;
}

void populate_snapshot(const DIJOYSTATE2* wheel_js, const DIJOYSTATE2* ped_js, const DIJOYSTATE2* shift_js, WheelRawSnapshot* out) {
    memset(out, 0, sizeof(*out));
    out->lX = 32767;
    out->pov = 0xFFFFFFFFu;

    if (wheel_js) {
        out->lX = wheel_js->lX;
        out->lY = wheel_js->lY;
        out->lZ = wheel_js->lZ;
        out->lRx = wheel_js->lRx;
        out->lRy = wheel_js->lRy;
        out->lRz = wheel_js->lRz;
        out->slider0 = wheel_js->rglSlider[0];
        out->slider1 = wheel_js->rglSlider[1];
        out->pov = wheel_js->rgdwPOV[0];
        uint32_t mask = 0u;
        for (int b = 0; b < 32; ++b) {
            if (wheel_js->rgbButtons[b] & 0x80u) {
                mask |= (1u << b);
            }
        }
        out->buttons_mask = mask;
    }

    if (ped_js) {
        out->has_separate_pedals_dev = 1;
        out->ped_lX = ped_js->lX;
        out->ped_lY = ped_js->lY;
        out->ped_lZ = ped_js->lZ;
        out->ped_lRz = ped_js->lRz;
        out->ped_slider0 = ped_js->rglSlider[0];
    }

    if (shift_js) {
        uint32_t smask = 0u;
        for (int b = 0; b < 8; ++b) {
            if (shift_js->rgbButtons[b] & 0x80u) {
                smask |= (1u << b);
            }
        }
        out->shifter_buttons_mask = smask;
    }
}

struct EnumScanCtx {
    HWND hwnd;
    bool wheel_opened;
    bool pedals_opened;
    bool shifter_opened;
};

BOOL CALLBACK enum_devices_cb(const DIDEVICEINSTANCEA* inst, void* user) {
    EnumScanCtx* ctx = reinterpret_cast<EnumScanCtx*>(user);
    if (!inst || !ctx) return DIENUM_STOP;

    uint16_t vid = (uint16_t)(inst->guidProduct.Data1 & 0xFFFFu);
    uint16_t pid = (uint16_t)((inst->guidProduct.Data1 >> 16) & 0xFFFFu);
    const char* name = inst->tszProductName;

    if (!g_wheel.dev && is_wheel_device(inst, vid, pid)) {
        if (open_di_slot(inst, ctx->hwnd, true, &g_wheel)) {
            ctx->wheel_opened = true;
            setup_ffb_effects(&g_wheel);
            fprintf(stderr, "[INPUT] Wheel connected: \"%s\" (VID=0x%04X PID=0x%04X FFB=%s)\n",
                    g_wheel.name, g_wheel.vid, g_wheel.pid, g_wheel.has_ffb ? "YES" : "NO");
        }
    } else if (!g_pedals.dev && is_standalone_pedals(vid, pid, name)) {
        if (open_di_slot(inst, ctx->hwnd, false, &g_pedals)) {
            ctx->pedals_opened = true;
            fprintf(stderr, "[INPUT] Pedals connected: \"%s\" (VID=0x%04X PID=0x%04X)\n",
                    g_pedals.name, g_pedals.vid, g_pedals.pid);
        }
    } else if (!g_shifter.dev && is_standalone_shifter(vid, pid, name)) {
        if (open_di_slot(inst, ctx->hwnd, false, &g_shifter)) {
            ctx->shifter_opened = true;
            fprintf(stderr, "[INPUT] Shifter connected: \"%s\" (VID=0x%04X PID=0x%04X)\n",
                    g_shifter.name, g_shifter.vid, g_shifter.pid);
        }
    }

    return DIENUM_CONTINUE;
}

void scan_dinput_devices(HWND hwnd) {
    if (!g_di && !g_di_init_failed) {
        if (FAILED(DirectInput8Create(GetModuleHandleA(nullptr), DIRECTINPUT_VERSION,
                                      IID_IDirectInput8A, reinterpret_cast<void**>(&g_di), nullptr))) {
            g_di_init_failed = true;
            return;
        }
    }
    if (!g_di) return;

    EnumScanCtx sctx = { hwnd, false, false, false };
    g_di->EnumDevices(DI8DEVCLASS_GAMECTRL, enum_devices_cb, &sctx, DIEDFL_ATTACHEDONLY);

    if (sctx.wheel_opened || sctx.pedals_opened) {
        DIJOYSTATE2 wjs = {}, pjs = {}, sjs = {};
        bool have_w = g_wheel.dev && poll_di_state(&g_wheel, &wjs);
        bool have_p = g_pedals.dev && poll_di_state(&g_pedals, &pjs);
        bool have_s = g_shifter.dev && poll_di_state(&g_shifter, &sjs);
        WheelRawSnapshot rest = {};
        populate_snapshot(have_w ? &wjs : nullptr, have_p ? &pjs : nullptr, have_s ? &sjs : nullptr, &rest);
        wheel_dinput_calibrate_rest(&rest, g_wheel.has_rz ? 1 : 0, g_wheel.is_thrustmaster ? 1 : 0, &g_cal);
        if (sctx.wheel_opened) {
            fprintf(stderr, "[INPUT] Wheel calibrated: combined=%d gas=%s(inv=%d) brake=%s(inv=%d)\n",
                    g_cal.combined_detected,
                    axis_id_name(g_cal.resolved_gas_axis), g_cal.invert_gas_detected,
                    axis_id_name(g_cal.resolved_brake_axis), g_cal.invert_brake_detected);
        }
        if (sctx.pedals_opened) {
            fprintf(stderr, "[INPUT] Pedals calibrated: gas=%s(inv=%d) brake=%s(inv=%d)\n",
                    axis_id_name(g_cal.ped_gas_axis), g_cal.ped_invert_gas_detected,
                    axis_id_name(g_cal.ped_brake_axis), g_cal.ped_invert_brake_detected);
        }
    }
}

} // namespace

void wheel_dinput_default_config(WheelConfig* out_cfg) {
    if (!out_cfg) return;
    out_cfg->deadzone = 0.01f;
    out_cfg->sensitivity = 1.0f;
    out_cfg->ffb_enabled = 1;
    out_cfg->ffb_strength = 0.70f;
    out_cfg->gas_axis = WHEEL_AXIS_AUTO;
    out_cfg->brake_axis = WHEEL_AXIS_AUTO;
    out_cfg->invert_gas = WHEEL_TRI_AUTO;
    out_cfg->invert_brake = WHEEL_TRI_AUTO;
    out_cfg->combined_pedals = WHEEL_TRI_AUTO;
}

WheelAxisId wheel_dinput_parse_axis(const char* name) {
    if (!name) return WHEEL_AXIS_AUTO;
    if (equals_ci(name, "x"))       return WHEEL_AXIS_X;
    if (equals_ci(name, "y"))       return WHEEL_AXIS_Y;
    if (equals_ci(name, "z"))       return WHEEL_AXIS_Z;
    if (equals_ci(name, "rx"))      return WHEEL_AXIS_RX;
    if (equals_ci(name, "ry"))      return WHEEL_AXIS_RY;
    if (equals_ci(name, "rz"))      return WHEEL_AXIS_RZ;
    if (equals_ci(name, "slider0")) return WHEEL_AXIS_SLIDER0;
    if (equals_ci(name, "slider1")) return WHEEL_AXIS_SLIDER1;
    return WHEEL_AXIS_AUTO;
}

WheelTriState wheel_dinput_parse_tristate(const char* val) {
    if (!val) return WHEEL_TRI_AUTO;
    if (equals_ci(val, "true") || strcmp(val, "1") == 0 || equals_ci(val, "on"))  return WHEEL_TRI_ON;
    if (equals_ci(val, "false") || strcmp(val, "0") == 0 || equals_ci(val, "off")) return WHEEL_TRI_OFF;
    return WHEEL_TRI_AUTO;
}

void wheel_dinput_configure(const WheelConfig* cfg) {
    ensure_cfg_initialized();
    if (!cfg) return;
    g_cfg = *cfg;
    g_cfg.deadzone = std::clamp(g_cfg.deadzone, 0.0f, 0.25f);
    g_cfg.sensitivity = std::clamp(g_cfg.sensitivity, 0.5f, 4.0f);
    g_cfg.ffb_enabled = g_cfg.ffb_enabled ? 1 : 0;
    g_cfg.ffb_strength = std::clamp(g_cfg.ffb_strength, 0.0f, 1.0f);
}

void wheel_dinput_calibrate_rest(const WheelRawSnapshot* rest, int has_rz_axis, int is_thrustmaster, WheelRestCalibration* out_cal) {
    if (!out_cal) return;
    memset(out_cal, 0, sizeof(*out_cal));
    if (!rest) return;

    out_cal->valid = 1;
    out_cal->has_rz = has_rz_axis ? 1 : 0;

    if (!has_rz_axis && rest->lY >= 20000 && rest->lY <= 45000) {
        out_cal->combined_detected = 1;
        out_cal->resolved_gas_axis = WHEEL_AXIS_Y;
        out_cal->resolved_brake_axis = WHEEL_AXIS_Y;
    } else if (has_rz_axis) {
        out_cal->resolved_gas_axis = is_thrustmaster ? WHEEL_AXIS_RZ : WHEEL_AXIS_Y;
        out_cal->resolved_brake_axis = is_thrustmaster ? WHEEL_AXIS_Y : WHEEL_AXIS_RZ;
        int def_inv = is_thrustmaster ? 1 : 0;
        out_cal->invert_gas_detected = detect_invert_from_rest(read_axis_value(rest, out_cal->resolved_gas_axis), def_inv);
        out_cal->invert_brake_detected = detect_invert_from_rest(read_axis_value(rest, out_cal->resolved_brake_axis), def_inv);
    } else {
        out_cal->resolved_gas_axis = WHEEL_AXIS_Y;
        out_cal->resolved_brake_axis = WHEEL_AXIS_Z;
        int def_inv = is_thrustmaster ? 1 : 0;
        out_cal->invert_gas_detected = detect_invert_from_rest(rest->lY, def_inv);
        out_cal->invert_brake_detected = detect_invert_from_rest(rest->lZ, def_inv);
    }

    if (rest->has_separate_pedals_dev) {
        if (rest->ped_lRz < 20000 || rest->ped_lRz > 45000) {
            out_cal->ped_gas_axis = WHEEL_AXIS_RZ;
            out_cal->ped_brake_axis = WHEEL_AXIS_Y;
        } else {
            out_cal->ped_gas_axis = WHEEL_AXIS_Y;
            out_cal->ped_brake_axis = WHEEL_AXIS_Z;
        }
        out_cal->ped_invert_gas_detected = detect_invert_from_rest(read_ped_axis_value(rest, out_cal->ped_gas_axis), 0);
        out_cal->ped_invert_brake_detected = detect_invert_from_rest(read_ped_axis_value(rest, out_cal->ped_brake_axis), 0);
    }
}

void wheel_dinput_map_state(const WheelRawSnapshot* raw, const WheelRestCalibration* cal, const WheelConfig* cfg, WheelMappedInput* out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!raw) return;

    WheelConfig def_cfg;
    if (!cfg) {
        wheel_dinput_default_config(&def_cfg);
        cfg = &def_cfg;
    }

    WheelRestCalibration fallback_cal = {};
    if (!cal || !cal->valid) {
        wheel_dinput_calibrate_rest(raw, 1, 1, &fallback_cal);
        cal = &fallback_cal;
    }

    out->connected = 1;

    /* Linear wheel steering with configurable deadzone and angle sensitivity scaling */
    float raw_s = ((float)raw->lX - 32767.5f) / 32767.5f;
    float dz = std::clamp(cfg->deadzone, 0.0f, 0.25f);
    float sens = std::clamp(cfg->sensitivity, 0.5f, 4.0f);
    float mag = fabsf(raw_s);
    if (mag > dz) {
        float scaled = (mag - dz) / std::max(0.01f, 1.0f - dz);
        out->steer = std::clamp(((raw_s < 0.0f) ? -scaled : scaled) * sens, -1.0f, 1.0f);
    }

    /* Wheel-connected pedals */
    bool use_combined = (cfg->combined_pedals == WHEEL_TRI_ON) ||
                        (cfg->combined_pedals == WHEEL_TRI_AUTO && cal->combined_detected);
    if (use_combined) {
        WheelAxisId comb_ax = (cfg->gas_axis != WHEEL_AXIS_AUTO) ? cfg->gas_axis : WHEEL_AXIS_Y;
        float val = (float)read_axis_value(raw, comb_ax);
        if (val < 32767.5f) {
            float g = (32767.5f - val) / 32767.5f;
            if (g > 0.02f) out->gas = std::clamp((g - 0.02f) / 0.98f, 0.0f, 1.0f);
        } else if (val > 32767.5f) {
            float b = (val - 32767.5f) / 32767.5f;
            if (b > 0.02f) out->brake = std::clamp((b - 0.02f) / 0.98f, 0.0f, 1.0f);
        }
    } else {
        WheelAxisId gas_ax = (cfg->gas_axis != WHEEL_AXIS_AUTO) ? cfg->gas_axis : cal->resolved_gas_axis;
        WheelAxisId brk_ax = (cfg->brake_axis != WHEEL_AXIS_AUTO) ? cfg->brake_axis : cal->resolved_brake_axis;
        int inv_g = (cfg->invert_gas != WHEEL_TRI_AUTO) ? (cfg->invert_gas == WHEEL_TRI_ON) : cal->invert_gas_detected;
        int inv_b = (cfg->invert_brake != WHEEL_TRI_AUTO) ? (cfg->invert_brake == WHEEL_TRI_ON) : cal->invert_brake_detected;
        out->gas = normalize_pedal_value(read_axis_value(raw, gas_ax), inv_g);
        out->brake = normalize_pedal_value(read_axis_value(raw, brk_ax), inv_b);
    }

    /* Standalone USB pedals (T-LCM / T-RJ12) */
    if (raw->has_separate_pedals_dev) {
        WheelAxisId p_gas_ax = (cfg->gas_axis != WHEEL_AXIS_AUTO) ? cfg->gas_axis : cal->ped_gas_axis;
        WheelAxisId p_brk_ax = (cfg->brake_axis != WHEEL_AXIS_AUTO) ? cfg->brake_axis : cal->ped_brake_axis;
        int p_inv_g = (cfg->invert_gas != WHEEL_TRI_AUTO) ? (cfg->invert_gas == WHEEL_TRI_ON) : cal->ped_invert_gas_detected;
        int p_inv_b = (cfg->invert_brake != WHEEL_TRI_AUTO) ? (cfg->invert_brake == WHEEL_TRI_ON) : cal->ped_invert_brake_detected;
        out->gas = std::max(out->gas, normalize_pedal_value(read_ped_axis_value(raw, p_gas_ax), p_inv_g));
        out->brake = std::max(out->brake, normalize_pedal_value(read_ped_axis_value(raw, p_brk_ax), p_inv_b));
    }

    /* Thrustmaster wheel rim buttons & paddles */
    uint32_t btn = raw->buttons_mask;
    out->gear_down = (btn & (1u << 0)) ? 1u : 0u; /* Left Paddle */
    out->gear_up   = (btn & (1u << 1)) ? 1u : 0u; /* Right Paddle */
    out->view      = (btn & (1u << 2)) ? 1u : 0u; /* Y / Triangle */
    if (btn & (1u << 3)) out->brake = 1.0f;       /* B / Circle backup brake */
    if (btn & (1u << 5)) out->gas   = 1.0f;       /* A / Cross backup gas / menu confirm */
    out->coin  = ((btn & (1u << 6)) || (btn & (1u << 8))) ? 1u : 0u; /* View / Share / Back */
    out->start = ((btn & (1u << 7)) || (btn & (1u << 9))) ? 1u : 0u; /* Menu / Options / Start */

    /* Wheel D-Pad POV */
    if (raw->pov != 0xFFFFFFFFu) {
        if (raw->pov >= 22500u && raw->pov <= 31500u)      out->pov_steer = -1.0f;
        else if (raw->pov >= 4500u && raw->pov <= 13500u) out->pov_steer =  1.0f;
    }

    /* Standalone TH8A / TH8S USB H-shifter (gears 1..4) */
    uint32_t sb = raw->shifter_buttons_mask;
    if (sb & (1u << 0))      out->direct_gear = 1u;
    else if (sb & (1u << 1)) out->direct_gear = 2u;
    else if (sb & (1u << 2)) out->direct_gear = 3u;
    else if (sb & (1u << 3)) out->direct_gear = 4u;
}

void wheel_dinput_notify_device_change(void) {
    InterlockedExchange(&g_rescan_requested, 1);
}

int wheel_dinput_poll(HWND hwnd, int window_active, WheelMappedInput* out) {
    ensure_cfg_initialized();
    if (out) memset(out, 0, sizeof(*out));

    bool do_scan = !g_initial_scan_done;
    if (!do_scan && g_rescan_requested != 0 && (g_scan_tick - g_last_scan_tick) >= 30u) {
        do_scan = true;
    }
    if (do_scan) {
        InterlockedExchange(&g_rescan_requested, 0);
        g_initial_scan_done = true;
        g_last_scan_tick = g_scan_tick;
        scan_dinput_devices(hwnd);
    }
    g_scan_tick++;

    if (!g_wheel.dev && !g_pedals.dev && !g_shifter.dev) {
        return 0;
    }

    DIJOYSTATE2 wjs = {}, pjs = {}, sjs = {};
    bool have_w = g_wheel.dev && poll_di_state(&g_wheel, &wjs);
    bool have_p = g_pedals.dev && poll_di_state(&g_pedals, &pjs);
    bool have_s = g_shifter.dev && poll_di_state(&g_shifter, &sjs);

    if (g_wheel.dev && g_wheel.fail_streak > 5) {
        fprintf(stderr, "[INPUT] Wheel disconnected: \"%s\"\n", g_wheel.name);
        release_ffb_effects();
        close_slot(&g_wheel, false);
        if (!g_pedals.dev) g_cal = WheelRestCalibration{};
        wheel_dinput_notify_device_change();
    }
    if (g_pedals.dev && g_pedals.fail_streak > 5) {
        fprintf(stderr, "[INPUT] Pedals disconnected: \"%s\"\n", g_pedals.name);
        close_slot(&g_pedals, false);
        if (!g_wheel.dev) g_cal = WheelRestCalibration{};
        wheel_dinput_notify_device_change();
    }
    if (g_shifter.dev && g_shifter.fail_streak > 5) {
        fprintf(stderr, "[INPUT] Shifter disconnected: \"%s\"\n", g_shifter.name);
        close_slot(&g_shifter, false);
    }

    if (!have_w && !have_p && !have_s) {
        return 0;
    }

    if (out) {
        if (!window_active) {
            out->connected = 1;
            return 1;
        }
        WheelRawSnapshot snap = {};
        populate_snapshot(have_w ? &wjs : nullptr, have_p ? &pjs : nullptr, have_s ? &sjs : nullptr, &snap);
        wheel_dinput_map_state(&snap, &g_cal, &g_cfg, out);
    }
    return 1;
}

void wheel_dinput_update_ffb(float steer_norm, float gas_norm, float brake_norm, int window_active) {
    ensure_cfg_initialized();
    if (!g_wheel.dev || !g_wheel.has_ffb) return;

    g_ffb_tick++;
    LONG target_spring = 0;
    LONG target_const = 0;

    if (g_cfg.ffb_enabled && window_active) {
        float g = std::clamp(gas_norm, 0.0f, 1.0f);
        float b = std::clamp(brake_norm, 0.0f, 1.0f);
        float s = std::clamp(steer_norm, -1.0f, 1.0f);
        target_spring = (LONG)((2200.0f + 4200.0f * g) * g_cfg.ffb_strength);
        target_const  = -(LONG)(s * (1800.0f * g + 2400.0f * b) * g_cfg.ffb_strength);
        target_spring = std::clamp<LONG>(target_spring, 0, 10000);
        target_const  = std::clamp<LONG>(target_const, -8500, 8500);
    }

    bool stopping = (target_spring == 0 && target_const == 0 && (g_last_spring_coeff != 0 || g_last_const_mag != 0));
    if (!stopping && (g_ffb_tick % 2u) != 0u) {
        return;
    }

    if (g_ffb_spring && labs(target_spring - g_last_spring_coeff) >= (stopping ? 1 : 120)) {
        DICONDITION cond = {};
        cond.lPositiveCoefficient = target_spring;
        cond.lNegativeCoefficient = target_spring;
        cond.dwPositiveSaturation = DI_FFNOMINALMAX;
        cond.dwNegativeSaturation = DI_FFNOMINALMAX;
        DIEFFECT eff = {};
        eff.dwSize = sizeof(eff);
        eff.cbTypeSpecificParams = sizeof(cond);
        eff.lpvTypeSpecificParams = &cond;
        g_ffb_spring->SetParameters(&eff, DIEP_TYPESPECIFICPARAMS | DIEP_NORESTART);
        g_last_spring_coeff = target_spring;
    }

    if (g_ffb_const && labs(target_const - g_last_const_mag) >= (stopping ? 1 : 120)) {
        DICONSTANTFORCE cf = {};
        cf.lMagnitude = target_const;
        DIEFFECT eff = {};
        eff.dwSize = sizeof(eff);
        eff.cbTypeSpecificParams = sizeof(cf);
        eff.lpvTypeSpecificParams = &cf;
        g_ffb_const->SetParameters(&eff, DIEP_TYPESPECIFICPARAMS | DIEP_NORESTART);
        g_last_const_mag = target_const;
    }
}

int wheel_dinput_get_label(char* out_buf, size_t cap) {
    if (!g_wheel.dev && !g_pedals.dev) return 0;
    if (out_buf && cap > 0u) {
        if (g_wheel.dev && g_pedals.dev) {
            snprintf(out_buf, cap, "%.36s + Pedals", g_wheel.name);
        } else if (g_wheel.dev) {
            snprintf(out_buf, cap, "%.48s", g_wheel.name);
        } else {
            snprintf(out_buf, cap, "%.48s", g_pedals.name);
        }
    }
    return 1;
}

void wheel_dinput_shutdown(void) {
    release_ffb_effects();
    close_slot(&g_wheel, true);
    close_slot(&g_pedals, false);
    close_slot(&g_shifter, false);
    if (g_di) {
        g_di->Release();
        g_di = nullptr;
    }
    g_di_init_failed = false;
    g_cal = WheelRestCalibration{};
    g_scan_tick = 0;
    g_ffb_tick = 0;
    g_initial_scan_done = false;
    g_rescan_requested = 0;
    g_last_scan_tick = 0;
}
