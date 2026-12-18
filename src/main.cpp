#include "recomp/dispatch.h"
#include "recomp/mem.h"
#include "runtime/guest_mem.h"
#include "runtime/gl_shim.h"
#include "runtime/sega_audio.h"
#include "runtime/input.h"
#include "runtime/lindbergh_hw.h"
#include "runtime/posix_shim.h"
#include "image_meta.h"

#include <windows.h>
#include <algorithm>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RECOMP_SEH_STOP_MAX_CALLS 0xE0524501u
#define RECOMP_SEH_FATAL          0xE0524502u

/* Prefer high-performance discrete NVIDIA / AMD GPU on Windows 10 & 11 hybrid CPU+iGPU systems (e.g. i9-12900K + RTX 3080 Ti) */
extern "C" {
__declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;
__declspec(dllexport) int   AmdPowerXpressRequestHighPerformance = 1;
}

namespace {

void enable_high_dpi_awareness() {
    /* Belt-and-suspenders fallback alongside embedded PerMonitorV2 manifest for Windows 10 (1607/1703+) & Windows 11 */
    HMODULE user32 = GetModuleHandleA("user32.dll");
    if (user32) {
        typedef BOOL (WINAPI *PFN_SetProcessDpiAwarenessContext)(HANDLE);
        auto fn_ctx = reinterpret_cast<PFN_SetProcessDpiAwarenessContext>(
            GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
        if (fn_ctx) {
            /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = (HANDLE)-4, PER_MONITOR_AWARE = (HANDLE)-3 */
            if (fn_ctx(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4))) ||
                fn_ctx(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-3)))) {
                return;
            }
        }
    }
    HMODULE shcore = LoadLibraryA("shcore.dll");
    if (shcore) {
        typedef HRESULT (WINAPI *PFN_SetProcessDpiAwareness)(int);
        auto fn_sh = reinterpret_cast<PFN_SetProcessDpiAwareness>(
            GetProcAddress(shcore, "SetProcessDpiAwareness"));
        if (fn_sh && SUCCEEDED(fn_sh(2 /* PROCESS_PER_MONITOR_DPI_AWARE */))) {
            return;
        }
    }
    if (user32) {
        typedef BOOL (WINAPI *PFN_SetProcessDPIAware)(void);
        auto fn_legacy = reinterpret_cast<PFN_SetProcessDPIAware>(
            GetProcAddress(user32, "SetProcessDPIAware"));
        if (fn_legacy) {
            fn_legacy();
        }
    }
}

struct AppConfig {
    char game_dir[1024] = {};
    int width = 1280;
    int height = 768;
    int fullscreen = 0;
    int vsync = 1;
    int aspect_mode = 0; /* 0 = auto, 1 = fit (5:3), 2 = stretch */
    float bloom = 0.30f;
    int mute = 0;
    float volume = 0.85f;
    int free_play = 1;
    float deadzone = 0.15f;
    int rumble = 1;
    WheelConfig wheel;
    AppConfig() { wheel_dinput_default_config(&wheel); }
};

int parse_bool_ci(const char* v) {
    if (!v) return 0;
    return (_stricmp(v, "true") == 0 || _stricmp(v, "1") == 0 ||
            _stricmp(v, "yes") == 0 || _stricmp(v, "on") == 0) ? 1 : 0;
}

int parse_aspect_mode(const char* v) {
    if (!v) return 0;
    if (_stricmp(v, "fit") == 0 || _stricmp(v, "5:3") == 0 || _stricmp(v, "letterbox") == 0) return 1;
    if (_stricmp(v, "stretch") == 0 || _stricmp(v, "fill") == 0) return 2;
    return 0; /* auto */
}

bool read_json_string(const char* json_path, const char* key_name, char* out_dir, size_t out_cap) {
    FILE* f = fopen(json_path, "rb");
    if (!f) return false;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';

    char needle[128];
    snprintf(needle, sizeof(needle), "\"%s\"", key_name);
    const char* p = strstr(buf, needle);
    if (!p) return false;
    p = strchr(p + strlen(needle), '"');
    if (!p) return false;
    ++p;
    size_t idx = 0;
    while (*p && *p != '"' && idx + 1 < out_cap) {
        if (p[0] == '\\' && p[1] == '\\') {
            out_dir[idx++] = '\\';
            p += 2;
        } else {
            out_dir[idx++] = *p++;
        }
    }
    out_dir[idx] = '\0';
    return idx > 0;
}

bool get_exe_dir(char* out, size_t cap) {
    if (!out || cap == 0) return false;
    DWORD len = GetModuleFileNameA(nullptr, out, (DWORD)cap);
    if (len == 0 || len >= cap) {
        out[0] = '\0';
        return false;
    }
    char* sep = strrchr(out, '\\');
    char* fsep = strrchr(out, '/');
    if (fsep && (!sep || fsep > sep)) sep = fsep;
    if (sep) {
        *sep = '\0';
    } else {
        out[0] = '.';
        out[1] = '\0';
    }
    return true;
}

bool is_regular_file(const char* path) {
    if (!path || !path[0]) return false;
    DWORD attr = GetFileAttributesA(path);
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

void parent_dir_of(const char* path, char* out, size_t cap) {
    if (!out || cap == 0) return;
    if (!path || !path[0]) {
        out[0] = '\0';
        return;
    }
    snprintf(out, cap, "%s", path);
    size_t n = strlen(out);
    while (n > 0 && (out[n - 1] == '\\' || out[n - 1] == '/')) {
        out[--n] = '\0';
    }
    char* sep = strrchr(out, '\\');
    char* fsep = strrchr(out, '/');
    if (fsep && (!sep || fsep > sep)) sep = fsep;
    if (sep) {
        *sep = '\0';
    } else {
        out[0] = '\0';
    }
}

bool is_abs_path(const char* p) {
    return p && (p[0] == '/' || p[0] == '\\' || (p[0] && p[1] == ':'));
}

bool resolve_jennifer_from_root(const char* root, char* out_elf, size_t elf_cap,
                                char* out_jennifer, size_t j_cap,
                                char* out_disk0, size_t d_cap) {
    if (!root || !root[0]) return false;
    char base[1024];
    snprintf(base, sizeof(base), "%s", root);
    size_t blen = strlen(base);
    while (blen > 0 && (base[blen - 1] == '\\' || base[blen - 1] == '/')) {
        base[--blen] = '\0';
    }
    if (blen == 0) return false;

    const char* suffixes[] = {
        "\\Jennifer",
        "\\Jennifer\\Jennifer",
        "\\disk0\\Jennifer\\Jennifer",
        "\\or2g\\disk0\\Jennifer\\Jennifer",
    };
    for (const char* suf : suffixes) {
        char cand[1024];
        snprintf(cand, sizeof(cand), "%s%s", base, suf);
        if (is_regular_file(cand)) {
            snprintf(out_elf, elf_cap, "%s", cand);
            parent_dir_of(cand, out_jennifer, j_cap);
            parent_dir_of(out_jennifer, out_disk0, d_cap);
            return true;
        }
    }
    return false;
}

void write_default_config(const char* path) {
    FILE* f = fopen(path, "w");
    if (!f) return;
    fprintf(f,
        "# OutRun 2 SP SDX (Win64 Native Recomp) User Settings\n"
        "# Place your 'or2g' (or 'Jennifer') folder inside 'game\\' next to outrun2sp.exe,\n"
        "# or set game_dir to the full path of your OutRun 2 SP SDX folder.\n"
        "game_dir = auto\n"
        "width = 1280\n"
        "height = 768\n"
        "fullscreen = false\n"
        "vsync = true\n"
        "aspect = auto\n"
        "bloom = 0.30\n"
        "mute = false\n"
        "volume = 0.85\n"
        "free_play = true\n"
        "deadzone = 0.15\n"
        "rumble = true\n"
        "\n"
        "# Thrustmaster / Steering Wheel & Pedals\n"
        "wheel_deadzone = 0.01\n"
        "wheel_sensitivity = 1.0\n"
        "wheel_ffb = true\n"
        "wheel_ffb_strength = 0.70\n"
        "wheel_gas_axis = auto\n"
        "wheel_brake_axis = auto\n"
        "wheel_invert_gas = auto\n"
        "wheel_invert_brake = auto\n"
        "wheel_combined_pedals = auto\n");
    fclose(f);
}

void load_config(const char* path, AppConfig* cfg) {
    FILE* f = fopen(path, "r");
    if (!f) {
        write_default_config(path);
        return;
    }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char* hash = strchr(line, '#');
        if (hash) *hash = '\0';
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char* k = line;
        char* v = eq + 1;
        while (*k == ' ' || *k == '\t') ++k;
        char* ke = k + strlen(k);
        while (ke > k && (ke[-1] == ' ' || ke[-1] == '\t' || ke[-1] == '\r' || ke[-1] == '\n')) *--ke = '\0';
        while (*v == ' ' || *v == '\t') ++v;
        char* ve = v + strlen(v);
        while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t' || ve[-1] == '\r' || ve[-1] == '\n')) *--ve = '\0';

        size_t vlen = strlen(v);
        if (vlen >= 2 && ((v[0] == '"' && v[vlen - 1] == '"') || (v[0] == '\'' && v[vlen - 1] == '\''))) {
            v[vlen - 1] = '\0';
            ++v;
        }

        if (_stricmp(k, "game_dir") == 0) {
            if (!v[0] || _stricmp(v, "auto") == 0) {
                cfg->game_dir[0] = '\0';
            } else {
                snprintf(cfg->game_dir, sizeof(cfg->game_dir), "%s", v);
            }
        }
        else if (_stricmp(k, "width") == 0) cfg->width = std::clamp(atoi(v), 320, 16384);
        else if (_stricmp(k, "height") == 0) cfg->height = std::clamp(atoi(v), 240, 16384);
        else if (_stricmp(k, "fullscreen") == 0) cfg->fullscreen = parse_bool_ci(v);
        else if (_stricmp(k, "vsync") == 0) cfg->vsync = parse_bool_ci(v);
        else if (_stricmp(k, "aspect") == 0) cfg->aspect_mode = parse_aspect_mode(v);
        else if (_stricmp(k, "bloom") == 0) cfg->bloom = std::clamp((float)atof(v), 0.0f, 1.0f);
        else if (_stricmp(k, "mute") == 0) cfg->mute = parse_bool_ci(v);
        else if (_stricmp(k, "volume") == 0) cfg->volume = std::clamp((float)atof(v), 0.0f, 1.0f);
        else if (_stricmp(k, "free_play") == 0) cfg->free_play = parse_bool_ci(v);
        else if (_stricmp(k, "deadzone") == 0) cfg->deadzone = std::clamp((float)atof(v), 0.02f, 0.45f);
        else if (_stricmp(k, "rumble") == 0) cfg->rumble = parse_bool_ci(v);
        else if (_stricmp(k, "wheel_deadzone") == 0) cfg->wheel.deadzone = std::clamp((float)atof(v), 0.0f, 0.25f);
        else if (_stricmp(k, "wheel_sensitivity") == 0) cfg->wheel.sensitivity = std::clamp((float)atof(v), 0.5f, 4.0f);
        else if (_stricmp(k, "wheel_ffb") == 0) cfg->wheel.ffb_enabled = parse_bool_ci(v);
        else if (_stricmp(k, "wheel_ffb_strength") == 0) cfg->wheel.ffb_strength = std::clamp((float)atof(v), 0.0f, 1.0f);
        else if (_stricmp(k, "wheel_gas_axis") == 0) cfg->wheel.gas_axis = wheel_dinput_parse_axis(v);
        else if (_stricmp(k, "wheel_brake_axis") == 0) cfg->wheel.brake_axis = wheel_dinput_parse_axis(v);
        else if (_stricmp(k, "wheel_invert_gas") == 0) cfg->wheel.invert_gas = wheel_dinput_parse_tristate(v);
        else if (_stricmp(k, "wheel_invert_brake") == 0) cfg->wheel.invert_brake = wheel_dinput_parse_tristate(v);
        else if (_stricmp(k, "wheel_combined_pedals") == 0) cfg->wheel.combined_pedals = wheel_dinput_parse_tristate(v);
    }
    fclose(f);
}

int run_guest_body(RecompContext* ctx, int skip_ctors, uint32_t argv_va) {
    if (!skip_ctors) {
        if (ctx->boot_trace) {
            fprintf(stderr, "[BOOT] Running %u static .ctors...\n", (unsigned)JENNIFER_CTOR_COUNT);
        }
        for (size_t i = 0; i < JENNIFER_CTOR_COUNT; ++i) {
            if (ctx->stop_requested) break;
            recomp_invoke_va(ctx, kJenniferCtors[i]);
        }
    }

    if (!ctx->stop_requested) {
        if (ctx->boot_trace) {
            fprintf(stderr, "[BOOT] Invoking main(1, argv, envp) at 0x%08x...\n", JENNIFER_MAIN_VA);
        }
        RECOMP_PUSH32(ctx, 0u);       /* envp */
        RECOMP_PUSH32(ctx, argv_va);  /* argv */
        RECOMP_PUSH32(ctx, 1u);       /* argc */
        recomp_invoke_va(ctx, JENNIFER_MAIN_VA);
        ctx->esp += 12u;
    }
    return 0;
}

DWORD g_last_seh_code = 0;

int seh_filter(EXCEPTION_POINTERS* ep, RecompContext* ctx) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    g_last_seh_code = code;
    if (code == RECOMP_SEH_STOP_MAX_CALLS) {
        fprintf(stderr, "[BOOT-TRACE] Stopped cleanly at max_calls=%llu\n",
                (unsigned long long)ctx->call_count);
        return EXCEPTION_EXECUTE_HANDLER;
    }
    if (code == RECOMP_SEH_FATAL) {
        return EXCEPTION_EXECUTE_HANDLER;
    }
    fprintf(stderr, "\n[SEH CRASH] Exception 0x%08lx at host RIP=%p (calls=%llu)\n",
            code, ep->ExceptionRecord->ExceptionAddress, (unsigned long long)ctx->call_count);
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
        uintptr_t fault = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
        uintptr_t base = (uintptr_t)g_runtime.arena;
        if (fault >= base && fault < base + 0x100000000ULL) {
            fprintf(stderr, "  Guest fault VA: 0x%08llx (%s)\n",
                    (unsigned long long)(fault - base),
                    ep->ExceptionRecord->ExceptionInformation[0] ? "WRITE" : "READ");
        } else {
            fprintf(stderr, "  Host fault addr: %p (outside 4 GiB arena)\n", (void*)fault);
        }
    }
    fprintf(stderr, "  eax=0x%08x ecx=0x%08x edx=0x%08x ebx=0x%08x\n",
            ctx->eax, ctx->ecx, ctx->edx, ctx->ebx);
    fprintf(stderr, "  esp=0x%08x ebp=0x%08x esi=0x%08x edi=0x%08x\n",
            ctx->esp, ctx->ebp, ctx->esi, ctx->edi);
    recomp_dump_trace(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}

int run_guest_seh(RecompContext* ctx, int skip_ctors, uint32_t argv_va) {
    __try {
        return run_guest_body(ctx, skip_ctors, argv_va);
    } __except (seh_filter(GetExceptionInformation(), ctx)) {
        return (g_last_seh_code == RECOMP_SEH_STOP_MAX_CALLS) ? 0 : 3;
    }
}

} // namespace

int main(int argc, char** argv) {
    enable_high_dpi_awareness();

    char cwd[1024] = ".";
    GetCurrentDirectoryA(sizeof(cwd), cwd);
    char exe_dir[1024] = ".";
    if (!get_exe_dir(exe_dir, sizeof(exe_dir))) {
        snprintf(exe_dir, sizeof(exe_dir), "%s", cwd);
    }

    char cfg_path[1024] = {};
    char cwd_cfg[1024] = {};
    char exe_cfg[1024] = {};
    snprintf(cwd_cfg, sizeof(cwd_cfg), "%s\\outrun2sp.toml", cwd);
    snprintf(exe_cfg, sizeof(exe_cfg), "%s\\outrun2sp.toml", exe_dir);
    if (is_regular_file(cwd_cfg)) {
        snprintf(cfg_path, sizeof(cfg_path), "%s", cwd_cfg);
    } else if (is_regular_file(exe_cfg)) {
        snprintf(cfg_path, sizeof(cfg_path), "%s", exe_cfg);
    } else {
        snprintf(cfg_path, sizeof(cfg_path), "%s", exe_cfg);
    }

    AppConfig cfg;
    load_config(cfg_path, &cfg);

    const char* save_root = is_regular_file("private\\game_paths.json") ? cwd : exe_dir;
    lindbergh_set_save_dir(save_root);
    guest_set_save_dir(save_root);

    const char* elf_arg = nullptr;
    const char* jennifer_arg = nullptr;
    const char* game_dir_arg = nullptr;
    int boot_trace = 0;
    uint64_t max_calls = 0;
    int headless = 0;
    int skip_ctors = 0;
    int diag = 0;
    int gl_debug = 0;
    int max_frames = 0;
    int capture_frame = 0;
    const char* capture_path = "";
    int smoke_play = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--elf") == 0 && i + 1 < argc) elf_arg = argv[++i];
        else if (strcmp(argv[i], "--jennifer-dir") == 0 && i + 1 < argc) jennifer_arg = argv[++i];
        else if (strcmp(argv[i], "--game-dir") == 0 && i + 1 < argc) game_dir_arg = argv[++i];
        else if (strcmp(argv[i], "--boot-trace") == 0) boot_trace = 1;
        else if (strcmp(argv[i], "--max-calls") == 0 && i + 1 < argc) max_calls = _strtoui64(argv[++i], nullptr, 10);
        else if (strcmp(argv[i], "--headless") == 0) headless = 1;
        else if (strcmp(argv[i], "--skip-ctors") == 0) skip_ctors = 1;
        else if (strcmp(argv[i], "--diag") == 0) diag = 1;
        else if (strcmp(argv[i], "--gl-debug") == 0) gl_debug = 1;
        else if (strcmp(argv[i], "--bloom") == 0 && i + 1 < argc) cfg.bloom = std::clamp((float)atof(argv[++i]), 0.0f, 1.0f);
        else if (strcmp(argv[i], "--aspect") == 0 && i + 1 < argc) cfg.aspect_mode = parse_aspect_mode(argv[++i]);
        else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) cfg.width = std::clamp(atoi(argv[++i]), 320, 16384);
        else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) cfg.height = std::clamp(atoi(argv[++i]), 240, 16384);
        else if (strcmp(argv[i], "--fullscreen") == 0) cfg.fullscreen = 1;
        else if (strcmp(argv[i], "--vsync") == 0 && i + 1 < argc) cfg.vsync = atoi(argv[++i]);
        else if (strcmp(argv[i], "--mute") == 0) cfg.mute = 1;
        else if (strcmp(argv[i], "--volume") == 0 && i + 1 < argc) cfg.volume = (float)atof(argv[++i]);
        else if (strcmp(argv[i], "--free-play") == 0 && i + 1 < argc) cfg.free_play = atoi(argv[++i]);
        else if (strcmp(argv[i], "--deadzone") == 0 && i + 1 < argc) cfg.deadzone = (float)atof(argv[++i]);
        else if (strcmp(argv[i], "--no-rumble") == 0) cfg.rumble = 0;
        else if (strcmp(argv[i], "--wheel-deadzone") == 0 && i + 1 < argc) cfg.wheel.deadzone = (float)atof(argv[++i]);
        else if (strcmp(argv[i], "--wheel-sensitivity") == 0 && i + 1 < argc) cfg.wheel.sensitivity = (float)atof(argv[++i]);
        else if (strcmp(argv[i], "--no-ffb") == 0) cfg.wheel.ffb_enabled = 0;
        else if (strcmp(argv[i], "--ffb-strength") == 0 && i + 1 < argc) cfg.wheel.ffb_strength = (float)atof(argv[++i]);
        else if (strcmp(argv[i], "--max-frames") == 0 && i + 1 < argc) max_frames = atoi(argv[++i]);
        else if (strcmp(argv[i], "--capture-frame") == 0 && i + 1 < argc) capture_frame = atoi(argv[++i]);
        else if (strcmp(argv[i], "--capture-path") == 0 && i + 1 < argc) capture_path = argv[++i];
        else if (strcmp(argv[i], "--smoke-play") == 0) smoke_play = 1;
        else if (strcmp(argv[i], "--capture-at") == 0 && i + 1 < argc) {
            const char* spec = argv[++i];
            const char* colon = strchr(spec, ':');
            if (colon) {
                int f = atoi(spec);
                const char* p = colon + 1;
                char full[1024];
                bool is_abs = (p[0] == '/' || p[0] == '\\' || (p[0] && p[1] == ':'));
                if (is_abs) snprintf(full, sizeof(full), "%s", p);
                else snprintf(full, sizeof(full), "%s\\%s", cwd, p);
                gl_shim_add_capture_frame(f, full);
            }
        }
    }

    char abs_capture[1024] = {};
    if (capture_path && capture_path[0]) {
        bool is_abs = (capture_path[0] == '/' || capture_path[0] == '\\' ||
                       (capture_path[0] && capture_path[1] == ':'));
        if (is_abs) {
            snprintf(abs_capture, sizeof(abs_capture), "%s", capture_path);
        } else {
            snprintf(abs_capture, sizeof(abs_capture), "%s\\%s", cwd, capture_path);
        }
    }

    if (diag) {
        lindbergh_set_diag(1);
        posix_shim_set_diag(1);
        sega_audio_set_diag(1);
    }
    gl_shim_set_debug(gl_debug);
    gl_shim_set_bloom(cfg.bloom);
    gl_shim_set_aspect_mode(cfg.aspect_mode);
    gl_shim_set_headless(headless);
    gl_shim_configure(cfg.width, cfg.height, cfg.fullscreen, cfg.vsync, max_frames, capture_frame, abs_capture);
    sega_audio_configure(cfg.mute, cfg.volume);
    input_set_free_play(cfg.free_play);
    input_set_smoke_play(smoke_play);
    input_configure(cfg.deadzone, cfg.rumble);
    input_configure_wheel(&cfg.wheel);

    char elf_path[1024] = {};
    char jennifer_dir[1024] = {};
    bool resolved_game = false;

    if (elf_arg || jennifer_arg) {
        if (elf_arg) snprintf(elf_path, sizeof(elf_path), "%s", elf_arg);
        if (jennifer_arg) snprintf(jennifer_dir, sizeof(jennifer_dir), "%s", jennifer_arg);
        if (!elf_path[0] && jennifer_dir[0]) {
            snprintf(elf_path, sizeof(elf_path), "%s\\Jennifer", jennifer_dir);
        }
        if (!jennifer_dir[0] && elf_path[0]) {
            parent_dir_of(elf_path, jennifer_dir, sizeof(jennifer_dir));
        }
        if (jennifer_dir[0]) {
            parent_dir_of(jennifer_dir, g_runtime.disk0_dir, sizeof(g_runtime.disk0_dir));
        }
        resolved_game = is_regular_file(elf_path);
    } else if (game_dir_arg && game_dir_arg[0]) {
        resolved_game = resolve_jennifer_from_root(game_dir_arg, elf_path, sizeof(elf_path),
                                                   jennifer_dir, sizeof(jennifer_dir),
                                                   g_runtime.disk0_dir, sizeof(g_runtime.disk0_dir));
        if (!resolved_game && !is_abs_path(game_dir_arg)) {
            char combined[1024];
            snprintf(combined, sizeof(combined), "%s\\%s", exe_dir, game_dir_arg);
            resolved_game = resolve_jennifer_from_root(combined, elf_path, sizeof(elf_path),
                                                       jennifer_dir, sizeof(jennifer_dir),
                                                       g_runtime.disk0_dir, sizeof(g_runtime.disk0_dir));
        }
    } else if (cfg.game_dir[0]) {
        resolved_game = resolve_jennifer_from_root(cfg.game_dir, elf_path, sizeof(elf_path),
                                                   jennifer_dir, sizeof(jennifer_dir),
                                                   g_runtime.disk0_dir, sizeof(g_runtime.disk0_dir));
        if (!resolved_game && !is_abs_path(cfg.game_dir)) {
            char combined[1024];
            snprintf(combined, sizeof(combined), "%s\\%s", exe_dir, cfg.game_dir);
            resolved_game = resolve_jennifer_from_root(combined, elf_path, sizeof(elf_path),
                                                       jennifer_dir, sizeof(jennifer_dir),
                                                       g_runtime.disk0_dir, sizeof(g_runtime.disk0_dir));
        }
    }

    if (!resolved_game && !elf_arg && !jennifer_arg && !game_dir_arg && !cfg.game_dir[0]) {
        char probe_roots[4][1024];
        snprintf(probe_roots[0], sizeof(probe_roots[0]), "%s\\game", exe_dir);
        snprintf(probe_roots[1], sizeof(probe_roots[1]), "%s", exe_dir);
        snprintf(probe_roots[2], sizeof(probe_roots[2]), "%s\\game", cwd);
        snprintf(probe_roots[3], sizeof(probe_roots[3]), "%s", cwd);
        for (int ri = 0; ri < 4 && !resolved_game; ++ri) {
            resolved_game = resolve_jennifer_from_root(probe_roots[ri], elf_path, sizeof(elf_path),
                                                       jennifer_dir, sizeof(jennifer_dir),
                                                       g_runtime.disk0_dir, sizeof(g_runtime.disk0_dir));
        }
    }

    if (!resolved_game && !elf_arg && !jennifer_arg && !game_dir_arg && !cfg.game_dir[0] &&
        is_regular_file("private\\game_paths.json")) {
        read_json_string("private\\game_paths.json", "jennifer_root", jennifer_dir, sizeof(jennifer_dir));
        read_json_string("private\\game_paths.json", "disk0_root", g_runtime.disk0_dir, sizeof(g_runtime.disk0_dir));
        if (is_regular_file("private\\assets\\Jennifer\\Jennifer")) {
            snprintf(elf_path, sizeof(elf_path), "private\\assets\\Jennifer\\Jennifer");
            resolved_game = true;
        } else if (jennifer_dir[0]) {
            snprintf(elf_path, sizeof(elf_path), "%s\\Jennifer", jennifer_dir);
            resolved_game = is_regular_file(elf_path);
        }
    }

    int arena_rc = resolved_game ? guest_arena_init(elf_path, jennifer_dir) : -4;
    if (!resolved_game || arena_rc != 0) {
        char msg[1536];
        const char* box_title = "OutRun 2 SP SDX - Game Files Required";
        if (resolved_game && (arena_rc == -7 || arena_rc == -8)) {
            box_title = "OutRun 2 SP SDX - Incompatible or Encrypted Game Binary";
            snprintf(msg, sizeof(msg),
                     "Found '%s', but it is either encrypted or a different game revision.\n\n"
                     "This native Win64 static recompilation requires the decrypted 32-bit ELF binary:\n"
                     "  OutRun 2 SP SDX (Rev 1.003, 2006-08-31, Sega Lindbergh Yellow)\n"
                     "  or2g\\disk0\\Jennifer\\Jennifer (entry VA 0x%08x)",
                     elf_path, (unsigned)JENNIFER_ENTRY_VA);
        } else if (resolved_game && arena_rc >= -3 && arena_rc <= -1) {
            box_title = "OutRun 2 SP SDX - Memory Allocation Failed";
            snprintf(msg, sizeof(msg),
                     "Failed to reserve/commit the 4 GiB 32-bit guest virtual address space (code %d).\n"
                     "Please close memory-heavy background programs and try again.",
                     arena_rc);
        } else {
            snprintf(msg, sizeof(msg),
                     "OutRun 2 SP SDX arcade game data ('Jennifer') was not found.\n\n"
                     "Please copy your OutRun 2 SP SDX 'or2g' folder (or 'Jennifer' folder) into:\n"
                     "  %s\\game\\\n\n"
                     "Or open outrun2sp.toml and set:\n"
                     "  game_dir = C:\\Path\\To\\OutRun 2 SP SDX\n\n"
                     "(Expected layout: <game_dir>\\or2g\\disk0\\Jennifer\\Jennifer)",
                     exe_dir);
        }
        fprintf(stderr, "Failed to initialize guest arena (%d): %s\n", arena_rc, msg);
        if (!headless) {
            MessageBoxA(nullptr, msg, box_title, MB_OK | MB_ICONERROR);
        }
        return 1;
    }

    RecompContext ctx;
    guest_context_init(&ctx);
    ctx.boot_trace = boot_trace;
    ctx.max_calls = max_calls;

    uint32_t arg0_va = guest_alloc_cstr("./Jennifer");
    uint32_t argv_va = guest_calloc(2u, 4u);
    MEM_W32(&ctx, argv_va + 0u, arg0_va);
    MEM_W32(&ctx, argv_va + 4u, 0u);

    int rc = run_guest_seh(&ctx, skip_ctors, argv_va);

    lindbergh_eeprom_flush();
    input_shutdown();
    sega_audio_shutdown();
    gl_shim_shutdown();

    /* Background guest pthreads (e.g. LXSYNC) may still be blocked on condvars; terminate process without releasing arena early */
    ExitProcess((UINT)rc);
}
