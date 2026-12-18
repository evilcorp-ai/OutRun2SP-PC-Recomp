#include "recomp/dispatch.h"
#include "recomp/mem.h"
#include "runtime/guest_mem.h"
#include "runtime/sega_audio.h"
#include "runtime/input.h"
#include "runtime/wheel_dinput.h"
#include "runtime/lindbergh_hw.h"
#include "runtime/plt_dispatch.h"
#include "image_meta.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

namespace {

int g_failures = 0;

#define CHECK(cond, msg) do {                                                \
    if (!(cond)) {                                                           \
        fprintf(stderr, "[FAIL] %s (line %d): %s\n", __func__, __LINE__, msg); \
        g_failures++;                                                        \
        return;                                                              \
    }                                                                        \
} while (0)

uint32_t ref_crc32_rev(const uint8_t* data, size_t len, uint32_t init_crc) {
    uint32_t crc = init_crc;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            if (crc & 1u) crc = (crc >> 1) ^ 0xEDB88320u;
            else crc >>= 1;
        }
    }
    return crc;
}

void test_elf_loaded() {
    CHECK(g_runtime.initialized == 1, "arena initialized");
    CHECK(g_runtime.arena[0x08048000u] == 0x7Fu &&
          g_runtime.arena[0x08048001u] == 'E' &&
          g_runtime.arena[0x08048002u] == 'L' &&
          g_runtime.arena[0x08048003u] == 'F',
          "ELF header mapped at 0x08048000");
    printf("[PASS] test_elf_loaded\n");
}

void test_guest_heap() {
    uint32_t a = guest_malloc(64u);
    uint32_t b = guest_calloc(16u, 4u);
    CHECK(a >= GUEST_HEAP_BASE && a < GUEST_HEAP_BASE + GUEST_HEAP_SIZE, "malloc in 32-bit guest heap");
    CHECK(b >= GUEST_HEAP_BASE && b < GUEST_HEAP_BASE + GUEST_HEAP_SIZE && a != b, "distinct calloc");

    for (uint32_t i = 0; i < 64u; ++i) {
        CHECK(g_runtime.arena[b + i] == 0, "calloc zeroed");
    }

    memcpy(g_runtime.arena + a, "OutRun2SP", 10);
    uint32_t c = guest_realloc(a, 512u);
    CHECK(c != 0 && strcmp((const char*)(g_runtime.arena + c), "OutRun2SP") == 0, "realloc preserved payload");

    guest_free(c);
    guest_free(b);
    printf("[PASS] test_guest_heap\n");
}

void test_dispatch_lookup() {
    CHECK(recomp_lookup(JENNIFER_MAIN_VA) != nullptr, "main VA present in dispatch table");
    CHECK(recomp_lookup(0x0804d754u) != nullptr, "_Z9game_initv present");
    CHECK(recomp_lookup(0x08195850u) != nullptr, "amCrc32RCreateTable present");
    CHECK(recomp_lookup(0x081958a8u) != nullptr, "amCrc32RGet present");
    CHECK(recomp_lookup(0x0804c2e8u) != nullptr, "PLT slot 0 present");
    printf("[PASS] test_dispatch_lookup (entries=%zu)\n", kRecompDispatchCount);
}

void test_lifted_bss_roundtrip() {
    RecompContext ctx;
    guest_context_init(&ctx);
    uint32_t esp0 = ctx.esp;

    /* _Z20book_set_quick_startl(1) at 0x080594ce */
    RECOMP_PUSH32(&ctx, 1u);
    CHECK(recomp_invoke_va(&ctx, 0x080594ceu) == 0, "invoke book_set_quick_start");
    ctx.esp += 4u;
    CHECK(ctx.esp == esp0, "esp restored after set");

    /* _Z20book_get_quick_startv() at 0x08059288 */
    CHECK(recomp_invoke_va(&ctx, 0x08059288u) == 0, "invoke book_get_quick_start");
    CHECK(ctx.eax == 1u, "book_get_quick_start returned 1");
    CHECK(ctx.esp == esp0, "esp restored after get");

    printf("[PASS] test_lifted_bss_roundtrip\n");
}

void test_lifted_crc32() {
    RecompContext ctx;
    guest_context_init(&ctx);
    uint32_t esp0 = ctx.esp;

    uint32_t table_va = guest_calloc(256u, 4u);
    const char* payload = "123456789";
    uint32_t data_va = guest_alloc_cstr(payload);

    /* amCrc32RCreateTable(table_va) at 0x08195850 */
    RECOMP_PUSH32(&ctx, table_va);
    CHECK(recomp_invoke_va(&ctx, 0x08195850u) == 0, "invoke amCrc32RCreateTable");
    ctx.esp += 4u;
    CHECK(ctx.esp == esp0, "esp balanced after CreateTable");

    /* amCrc32RGet(table_va, 9, data_va, 0xFFFFFFFF) at 0x081958a8 */
    RECOMP_PUSH32(&ctx, 0xFFFFFFFFu);
    RECOMP_PUSH32(&ctx, data_va);
    RECOMP_PUSH32(&ctx, 9u);
    RECOMP_PUSH32(&ctx, table_va);
    CHECK(recomp_invoke_va(&ctx, 0x081958a8u) == 0, "invoke amCrc32RGet");
    ctx.esp += 16u;
    CHECK(ctx.esp == esp0, "esp balanced after amCrc32RGet");

    uint32_t expected = ref_crc32_rev((const uint8_t*)payload, 9u, 0xFFFFFFFFu);
    CHECK(ctx.eax == expected, "lifted amCrc32RGet matches reference CRC32");
    CHECK((~ctx.eax) == 0xCBF43926u, "standard CRC32 check value 0xCBF43926");

    guest_free(data_va);
    guest_free(table_va);
    printf("[PASS] test_lifted_crc32 (crc=~0x%08x = 0x%08x)\n", ctx.eax, ~ctx.eax);
}

void test_manifest_hook_dipsw() {
    RecompContext ctx;
    guest_context_init(&ctx);
    uint32_t esp0 = ctx.esp;

    uint32_t out_va = guest_malloc(4u);
    MEM_W8(&ctx, out_va, 0u);

    /* amDipswGetData(&out) at 0x08190db6 */
    RECOMP_PUSH32(&ctx, out_va);
    CHECK(recomp_invoke_va(&ctx, 0x08190db6u) == 0, "invoke amDipswGetData hook");
    ctx.esp += 4u;
    CHECK(ctx.eax == 0u, "amDipswGetData returned 0 (OK)");
    CHECK(MEM_R8(&ctx, out_va) == 0xFFu, "amDipswGetData wrote 0xFF to *out");
    CHECK(ctx.esp == esp0, "esp balanced after hook");

    guest_free(out_va);
    printf("[PASS] test_manifest_hook_dipsw\n");
}

void test_eeprom_roundtrip() {
    RecompContext ctx;
    guest_context_init(&ctx);
    uint32_t esp0 = ctx.esp;

    /* amEepromInit at 0x08192408 */
    CHECK(recomp_invoke_va(&ctx, 0x08192408u) == 0, "invoke amEepromInit");
    CHECK(ctx.eax == 0u, "amEepromInit returned 0");

    uint32_t src_va = guest_alloc_cstr("OUTRUN2SP_EEPROM");
    uint32_t dst_va = guest_calloc(32u, 1u);

    /* amEepromWrite(src, addr=0x40, len=17) at 0x081926d3 */
    RECOMP_PUSH32(&ctx, 17u);
    RECOMP_PUSH32(&ctx, 0x40u);
    RECOMP_PUSH32(&ctx, src_va);
    CHECK(recomp_invoke_va(&ctx, 0x081926d3u) == 0, "invoke amEepromWrite");
    ctx.esp += 12u;
    CHECK(ctx.eax == 0u, "amEepromWrite returned 0");

    /* amEepromRead(addr=0x40, dst, len=17) at 0x081925c3 */
    RECOMP_PUSH32(&ctx, 17u);
    RECOMP_PUSH32(&ctx, dst_va);
    RECOMP_PUSH32(&ctx, 0x40u);
    CHECK(recomp_invoke_va(&ctx, 0x081925c3u) == 0, "invoke amEepromRead");
    ctx.esp += 12u;
    CHECK(ctx.eax == 0u, "amEepromRead returned 0");
    CHECK(strcmp((const char*)(g_runtime.arena + dst_va), "OUTRUN2SP_EEPROM") == 0, "EEPROM payload round-tripped");
    CHECK(ctx.esp == esp0, "esp balanced after EEPROM");

    guest_free(dst_va);
    guest_free(src_va);
    printf("[PASS] test_eeprom_roundtrip\n");
}

void test_segaapi_create_buffer() {
    sega_audio_configure(1, 0.0f);
    RecompContext ctx;
    guest_context_init(&ctx);

    uint32_t cfg_va = guest_calloc(36u, 1u);
    uint32_t handle_va = guest_calloc(4u, 1u);
    MEM_W32(&ctx, cfg_va + 0x04u, 48000u);
    MEM_W32(&ctx, cfg_va + 0x08u, 0x20u);
    MEM_W32(&ctx, cfg_va + 0x0Cu, 2u);
    MEM_W32(&ctx, cfg_va + 0x18u, 0x4000u);

    RECOMP_PUSH32(&ctx, handle_va);
    RECOMP_PUSH32(&ctx, 0u);
    RECOMP_PUSH32(&ctx, 0u);
    RECOMP_PUSH32(&ctx, cfg_va);
    RECOMP_PUSH32(&ctx, 0xDEAD0002u);
    recomp_plt_call(&ctx, "SEGAAPI_CreateBuffer");
    ctx.esp += 16u;

    uint32_t pcm_va = MEM_R32(&ctx, cfg_va + 0x20u);
    uint32_t h = MEM_R32(&ctx, handle_va);
    CHECK(ctx.eax == 0u, "SEGAAPI_CreateBuffer returned 0");
    CHECK(pcm_va >= GUEST_HEAP_BASE && pcm_va < GUEST_HEAP_BASE + GUEST_HEAP_SIZE, "PCM buffer allocated in guest heap");
    CHECK(h != 0u, "valid SEGAAPI buffer handle written");

    uint32_t esp_check = ctx.esp;

    /* Test SEGAAPI_SetSynthParam (atten & pitch), SetSynthParamMultiple, SetSendRouting/Level, SetChannelVolume, SetReleaseState */
    RECOMP_PUSH32(&ctx, 1440u);
    RECOMP_PUSH32(&ctx, 0u);
    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD0003u);
    recomp_plt_call(&ctx, "SEGAAPI_SetSynthParam");
    ctx.esp += 12u;
    CHECK(ctx.eax == 0u && ctx.esp == esp_check, "SEGAAPI_SetSynthParam atten balanced");

    uint32_t pairs_va = guest_calloc(2u, 8u);
    MEM_W32(&ctx, pairs_va + 0u, 0u);
    MEM_W32(&ctx, pairs_va + 4u, 0u);
    MEM_W32(&ctx, pairs_va + 8u, 1u);
    MEM_W32(&ctx, pairs_va + 12u, 1200u);
    RECOMP_PUSH32(&ctx, pairs_va);
    RECOMP_PUSH32(&ctx, 2u);
    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD0004u);
    recomp_plt_call(&ctx, "SEGAAPI_SetSynthParamMultiple");
    ctx.esp += 12u;
    CHECK(ctx.eax == 0u && ctx.esp == esp_check, "SEGAAPI_SetSynthParamMultiple balanced");

    RECOMP_PUSH32(&ctx, 0u);
    RECOMP_PUSH32(&ctx, 0u);
    RECOMP_PUSH32(&ctx, 0u);
    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD0005u);
    recomp_plt_call(&ctx, "SEGAAPI_SetSendRouting");
    ctx.esp += 16u;
    CHECK(ctx.eax == 0u && ctx.esp == esp_check, "SEGAAPI_SetSendRouting balanced");

    RECOMP_PUSH32(&ctx, 0xFFFFFFFFu);
    RECOMP_PUSH32(&ctx, 0u);
    RECOMP_PUSH32(&ctx, 0u);
    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD0006u);
    recomp_plt_call(&ctx, "SEGAAPI_SetSendLevel");
    ctx.esp += 16u;
    CHECK(ctx.eax == 0u && ctx.esp == esp_check, "SEGAAPI_SetSendLevel balanced");

    RECOMP_PUSH32(&ctx, 0xFFFFFFFFu);
    RECOMP_PUSH32(&ctx, 0u);
    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD0007u);
    recomp_plt_call(&ctx, "SEGAAPI_SetChannelVolume");
    ctx.esp += 12u;
    CHECK(ctx.eax == 0u && ctx.esp == esp_check, "SEGAAPI_SetChannelVolume balanced");

    RECOMP_PUSH32(&ctx, 1u);
    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD0008u);
    recomp_plt_call(&ctx, "SEGAAPI_SetReleaseState");
    ctx.esp += 8u;
    CHECK(ctx.eax == 0u && ctx.esp == esp_check, "SEGAAPI_SetReleaseState balanced");

    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD0009u);
    recomp_plt_call(&ctx, "SEGAAPI_DestroyBuffer");
    ctx.esp += 4u;
    CHECK(ctx.eax == 0u && ctx.esp == esp_check, "SEGAAPI_DestroyBuffer balanced");

    sega_audio_shutdown();
    guest_free(pairs_va);
    guest_free(handle_va);
    guest_free(cfg_va);
    printf("[PASS] test_segaapi_create_buffer (handle=0x%x buf=0x%08x)\n", h, pcm_va);
}

void test_sega_audio_stereo_and_synth() {
    sega_audio_configure(1, 0.0f);
    RecompContext ctx;
    guest_context_init(&ctx);

    uint32_t cfg_va = guest_calloc(36u, 1u);
    uint32_t handle_va = guest_calloc(4u, 1u);
    MEM_W32(&ctx, cfg_va + 0x04u, 44100u); /* sample_rate */
    MEM_W32(&ctx, cfg_va + 0x08u, 0x20u);  /* 16-bit PCM */
    MEM_W32(&ctx, cfg_va + 0x0Cu, 1u);     /* mono criAu voice */
    MEM_W32(&ctx, cfg_va + 0x18u, 0x2000u);

    RECOMP_PUSH32(&ctx, handle_va);
    RECOMP_PUSH32(&ctx, 0x081887f0u);
    RECOMP_PUSH32(&ctx, 1u);
    RECOMP_PUSH32(&ctx, cfg_va);
    RECOMP_PUSH32(&ctx, 0xDEAD0101u);
    recomp_plt_call(&ctx, "SEGAAPI_CreateBuffer");
    ctx.esp += 16u;

    uint32_t pcm_va = MEM_R32(&ctx, cfg_va + 0x20u);
    uint32_t h = MEM_R32(&ctx, handle_va);
    CHECK(ctx.eax == 0u, "SEGAAPI_CreateBuffer mono returned 0");
    CHECK(pcm_va >= GUEST_HEAP_BASE && pcm_va < GUEST_HEAP_BASE + GUEST_HEAP_SIZE, "mono PCM allocated in heap");
    CHECK(h != 0u, "valid mono handle allocated");

    uint32_t esp_check = ctx.esp;

    /* SetSendLevel on send=0 (default L=0) and send=1 (default R=1, without explicit SetSendRouting) */
    RECOMP_PUSH32(&ctx, 0xB504FFFFu);
    RECOMP_PUSH32(&ctx, 0u);
    RECOMP_PUSH32(&ctx, 0u);
    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD0102u);
    recomp_plt_call(&ctx, "SEGAAPI_SetSendLevel");
    ctx.esp += 16u;
    CHECK(ctx.eax == 0u && ctx.esp == esp_check, "SetSendLevel send=0 balanced");

    RECOMP_PUSH32(&ctx, 0xB504FFFFu);
    RECOMP_PUSH32(&ctx, 1u);
    RECOMP_PUSH32(&ctx, 0u);
    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD0103u);
    recomp_plt_call(&ctx, "SEGAAPI_SetSendLevel");
    ctx.esp += 16u;
    CHECK(ctx.eax == 0u && ctx.esp == esp_check, "SetSendLevel send=1 balanced");

    /* SetSynthParam attenuation (param=0) & pitch (param=1) + SetSynthParamMultiple */
    RECOMP_PUSH32(&ctx, 300u);
    RECOMP_PUSH32(&ctx, 0u);
    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD0104u);
    recomp_plt_call(&ctx, "SEGAAPI_SetSynthParam");
    ctx.esp += 12u;
    CHECK(ctx.eax == 0u && ctx.esp == esp_check, "SetSynthParam atten balanced");

    RECOMP_PUSH32(&ctx, (uint32_t)-200);
    RECOMP_PUSH32(&ctx, 1u);
    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD0105u);
    recomp_plt_call(&ctx, "SEGAAPI_SetSynthParam");
    ctx.esp += 12u;
    CHECK(ctx.eax == 0u && ctx.esp == esp_check, "SetSynthParam pitch balanced");

    uint32_t pairs_va = guest_calloc(2u, 8u);
    MEM_W32(&ctx, pairs_va + 0u, 0u);
    MEM_W32(&ctx, pairs_va + 4u, 55u);
    MEM_W32(&ctx, pairs_va + 8u, 1u);
    MEM_W32(&ctx, pairs_va + 12u, 600u);
    RECOMP_PUSH32(&ctx, pairs_va);
    RECOMP_PUSH32(&ctx, 2u);
    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD0106u);
    recomp_plt_call(&ctx, "SEGAAPI_SetSynthParamMultiple");
    ctx.esp += 12u;
    CHECK(ctx.eax == 0u && ctx.esp == esp_check, "SetSynthParamMultiple balanced");

    /* Play -> GetPlaybackStatus(1) -> SetReleaseState(1) -> Stop -> GetPlaybackStatus(0) */
    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD0107u);
    recomp_plt_call(&ctx, "SEGAAPI_Play");
    ctx.esp += 4u;
    CHECK(ctx.eax == 0u && ctx.esp == esp_check, "Play returned 0");

    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD0108u);
    recomp_plt_call(&ctx, "SEGAAPI_GetPlaybackStatus");
    ctx.esp += 4u;
    CHECK(ctx.eax == 1u && ctx.esp == esp_check, "GetPlaybackStatus == 1 while playing");

    RECOMP_PUSH32(&ctx, 1u);
    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD0109u);
    recomp_plt_call(&ctx, "SEGAAPI_SetReleaseState");
    ctx.esp += 8u;
    CHECK(ctx.eax == 0u && ctx.esp == esp_check, "SetReleaseState(1) balanced");

    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD010Au);
    recomp_plt_call(&ctx, "SEGAAPI_Stop");
    ctx.esp += 4u;
    CHECK(ctx.eax == 0u && ctx.esp == esp_check, "Stop returned 0");

    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD010Bu);
    recomp_plt_call(&ctx, "SEGAAPI_GetPlaybackStatus");
    ctx.esp += 4u;
    CHECK(ctx.eax == 0u && ctx.esp == esp_check, "GetPlaybackStatus == 0 after Stop");

    RECOMP_PUSH32(&ctx, h);
    RECOMP_PUSH32(&ctx, 0xDEAD010Cu);
    recomp_plt_call(&ctx, "SEGAAPI_DestroyBuffer");
    ctx.esp += 4u;
    CHECK(ctx.eax == 0u && ctx.esp == esp_check, "DestroyBuffer returned 0");

    sega_audio_shutdown();
    guest_free(pairs_va);
    guest_free(handle_va);
    guest_free(cfg_va);
    printf("[PASS] test_sega_audio_stereo_and_synth\n");
}

void test_xbox_controller_mapping() {
    input_configure(0.15f, 1);
    InputState st = {};
    st.gear = 1u;
    st.free_play = 1u;

    /* Deadzone suppression */
    input_apply_xbox_state(0.10f, 0.0f, 0.0f, 0u, &st);
    CHECK(st.steer == 0x80u, "deadzone keeps steer centered");
    CHECK(st.gas == 0x10u && st.brake == 0x10u, "pedals at rest 0x10");

    /* Full right / full left / smooth mid-stick curve (exact arcade span 0x28..0xD8) */
    input_apply_xbox_state(1.0f, 0.0f, 0.0f, 0u, &st);
    CHECK(st.steer == 0xD8u, "full right maps to 0xD8");
    input_apply_xbox_state(-1.0f, 0.0f, 0.0f, 0u, &st);
    CHECK(st.steer == 0x28u, "full left maps to 0x28");
    input_apply_xbox_state(0.575f, 0.0f, 0.0f, 0u, &st);
    CHECK(st.steer > 0x80u && st.steer < 0xD8u, "mid-stick analog curve maps smoothly");

    /* Analog triggers RT / LT */
    input_apply_xbox_state(0.0f, 0.5f, 1.0f, 0u, &st);
    CHECK(st.gas >= 0x7Eu && st.gas <= 0x82u, "half RT maps to ~0x80");
    CHECK(st.brake == 0xF0u, "full LT maps to 0xF0");

    /* Buttons: Start, Y, Back, A, B, X, RB/LB gear, D-pad */
    input_apply_xbox_state(0.0f, 0.0f, 0.0f, 0x0010u | 0x8000u | 0x0020u | 0x1000u, &st);
    CHECK(st.start == 1u && st.view == 1u, "Start and Y mapped");
    CHECK(st.credit_btn == 1u && st.coin_pulse == 1u, "Back maps to Coin");
    CHECK(st.gas == 0xF0u, "A maps to full gas");
    CHECK(st.free_play == 1u, "free_play preserved");

    input_apply_xbox_state(0.0f, 0.0f, 0.0f, 0x2000u, &st);
    CHECK(st.brake == 0xF0u, "B maps to full brake");
    input_apply_xbox_state(0.0f, 0.0f, 0.0f, 0x4000u, &st);
    CHECK(st.brake == 0xF0u, "X maps to full brake");

    input_apply_xbox_state(0.0f, 0.0f, 0.0f, 0x0200u, &st);
    CHECK(st.gear == 2u, "RB shifts up 1 -> 2");
    input_apply_xbox_state(0.0f, 0.0f, 0.0f, 0x0100u, &st);
    CHECK(st.gear == 1u, "LB shifts down 2 -> 1");

    input_apply_xbox_state(0.0f, 0.0f, 0.0f, 0x0004u, &st);
    CHECK(st.steer == 0x28u, "D-pad Left steers left");
    input_apply_xbox_state(0.0f, 0.0f, 0.0f, 0x0008u, &st);
    CHECK(st.steer == 0xD8u, "D-pad Right steers right");

    char disk1_win[1024] = {};
    guest_set_save_dir("C:\\TestRoot");
    guest_resolve_path("/home/disk1/rankingdata/ranking_data.bin", disk1_win, sizeof(disk1_win));
    CHECK(strstr(disk1_win, "TestRoot\\resources\\saves\\disk1\\rankingdata\\ranking_data.bin") != nullptr,
          "/home/disk1/ remaps into persistent save directory");

    printf("[PASS] test_xbox_controller_mapping\n");
}

void test_jvs_and_freeplay_injection() {
    RecompContext ctx;
    guest_context_init(&ctx);
    uint32_t esp0 = ctx.esp;

    InputState s = {
        0xC0u, /* steer */
        0xE0u, /* gas */
        0x10u, /* brake */
        3u,    /* gear 3 */
        1u,    /* start */
        1u,    /* view */
        0u, 0u, 0u, 0u,
        1u     /* free_play on */
    };
    input_set_state_for_test(&s);

    RECOMP_PUSH32(&ctx, 0xDEAD0010u);
    hook_ArcadeServer(&ctx);
    CHECK(ctx.esp == esp0, "esp balanced after hook_ArcadeServer");

    CHECK(MEM_R8(&ctx, 0x089498dfu) == 1u, "free_play byte set at 0x089498df");
    CHECK(MEM_R8(&ctx, 0x0893bedcu) == (0x80u | 0x02u | 0x04u), "P1 switch byte Start+View+Gear3");
    CHECK(MEM_R8(&ctx, 0x0893beedu) == 0xC0u, "P1 steer written to ch0");
    CHECK(MEM_R8(&ctx, 0x0893bef3u) == 0xE0u, "P1 gas written to ch1");
    CHECK(MEM_R8(&ctx, 0x0893bef9u) == 0x10u, "P1 brake written to ch2");
    CHECK(MEM_R8(&ctx, 0x0893bf05u) == 0x80u, "P2 steer neutral at ch4");
    CHECK(MEM_R8(&ctx, 0x0893bf0bu) == 0x10u, "P2 gas neutral at ch5");
    CHECK(MEM_R8(&ctx, 0x0893bf11u) == 0x10u, "P2 brake neutral at ch6");

    s.free_play = 0u;
    input_set_state_for_test(&s);
    RECOMP_PUSH32(&ctx, 0xDEAD0011u);
    hook_ArcadeServer(&ctx);
    CHECK(ctx.esp == esp0, "esp balanced on second hook_ArcadeServer");
    CHECK(MEM_R8(&ctx, 0x089498dfu) == 0u, "free_play byte cleared at 0x089498df");

    /* Verify ArcadeUpDateDongleStatus returns 1 (valid) and ArcadeIsDongleError returns 0 */
    CHECK(recomp_invoke_va(&ctx, 0x08103a7eu) == 0, "invoke ArcadeUpDateDongleStatus");
    CHECK(ctx.eax == 1u, "ArcadeUpDateDongleStatus returned 1 (valid)");
    CHECK(ctx.esp == esp0, "esp balanced after ArcadeUpDateDongleStatus");

    CHECK(recomp_invoke_va(&ctx, 0x08103d2du) == 0, "invoke ArcadeIsDongleError");
    CHECK(ctx.eax == 0u, "ArcadeIsDongleError returned 0 (no error)");
    CHECK(ctx.esp == esp0, "esp balanced after ArcadeIsDongleError");

    printf("[PASS] test_jvs_and_freeplay_injection\n");
}

void test_thrustmaster_wheel_and_pedals() {
    WheelConfig cfg;
    wheel_dinput_default_config(&cfg);

    /* 1. Thrustmaster Separate Pedals (TX / TMX / T300 / T248 / T128 / TS-XW) */
    WheelRawSnapshot rest_tm = {};
    rest_tm.lX = 32767;
    rest_tm.lY = 65535;
    rest_tm.lRz = 65535;
    rest_tm.pov = 0xFFFFFFFFu;

    WheelRestCalibration cal_tm = {};
    wheel_dinput_calibrate_rest(&rest_tm, 1, 1, &cal_tm);
    CHECK(cal_tm.valid == 1, "calibration valid");
    CHECK(cal_tm.combined_detected == 0, "Thrustmaster separate pedals detected");
    CHECK(cal_tm.resolved_gas_axis == WHEEL_AXIS_RZ && cal_tm.invert_gas_detected == 1, "TM gas RZ inverted");
    CHECK(cal_tm.resolved_brake_axis == WHEEL_AXIS_Y && cal_tm.invert_brake_detected == 1, "TM brake Y inverted");

    WheelMappedInput out = {};
    WheelRawSnapshot snap = rest_tm;
    snap.lX = 32767 + 150; /* inside 0.01 deadzone */
    wheel_dinput_map_state(&snap, &cal_tm, &cfg, &out);
    CHECK(fabsf(out.steer) < 0.001f, "center jitter within deadzone ignored");
    CHECK(out.gas < 0.001f && out.brake < 0.001f, "resting inverted pedals read 0");

    snap = rest_tm;
    snap.lX = 65535;
    snap.lRz = 0; /* full gas */
    snap.lY = 0;  /* full brake */
    wheel_dinput_map_state(&snap, &cal_tm, &cfg, &out);
    CHECK(out.steer > 0.99f, "full right wheel -> +1.0");
    CHECK(out.gas > 0.99f, "full gas RZ -> 1.0");
    CHECK(out.brake > 0.99f, "full brake Y -> 1.0");

    snap = rest_tm;
    snap.lX = 0;
    wheel_dinput_map_state(&snap, &cal_tm, &cfg, &out);
    CHECK(out.steer < -0.99f, "full left wheel -> -1.0");

    /* Sensitivity scaling for 900/1080-degree wheels */
    WheelConfig sens_cfg = cfg;
    sens_cfg.sensitivity = 2.0f;
    snap = rest_tm;
    snap.lX = 49151; /* +0.5 wheel rotation */
    wheel_dinput_map_state(&snap, &cal_tm, &sens_cfg, &out);
    CHECK(out.steer > 0.97f, "sensitivity 2.0 hits lock around half turn");

    /* 2. Combined Pedals Auto-Detect */
    WheelRawSnapshot rest_comb = {};
    rest_comb.lX = 32767;
    rest_comb.lY = 32767;
    rest_comb.pov = 0xFFFFFFFFu;
    WheelRestCalibration cal_comb = {};
    wheel_dinput_calibrate_rest(&rest_comb, 0, 1, &cal_comb);
    CHECK(cal_comb.combined_detected == 1, "combined pedals detected when !has_rz and lY centered");

    snap = rest_comb;
    snap.lY = 0;
    wheel_dinput_map_state(&snap, &cal_comb, &cfg, &out);
    CHECK(out.gas > 0.99f && out.brake < 0.001f, "combined Y=0 -> full gas");

    snap.lY = 65535;
    wheel_dinput_map_state(&snap, &cal_comb, &cfg, &out);
    CHECK(out.brake > 0.99f && out.gas < 0.001f, "combined Y=65535 -> full brake");

    /* 3. Standalone USB Pedals (T-LCM) + Rim Paddles/Buttons + TH8A Shifter */
    WheelRawSnapshot rest_tlcm = rest_tm;
    rest_tlcm.has_separate_pedals_dev = 1;
    rest_tlcm.ped_lRz = 0;
    rest_tlcm.ped_lY = 0;
    WheelRestCalibration cal_tlcm = {};
    wheel_dinput_calibrate_rest(&rest_tlcm, 1, 1, &cal_tlcm);
    CHECK(cal_tlcm.ped_gas_axis == WHEEL_AXIS_RZ && cal_tlcm.ped_invert_gas_detected == 0, "T-LCM gas non-inverted");
    CHECK(cal_tlcm.ped_brake_axis == WHEEL_AXIS_Y && cal_tlcm.ped_invert_brake_detected == 0, "T-LCM brake non-inverted");

    snap = rest_tlcm;
    snap.ped_lRz = 65535;
    snap.ped_lY = 32768;
    snap.buttons_mask = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 6) | (1u << 9);
    snap.shifter_buttons_mask = (1u << 2); /* TH8A gear 3 */
    wheel_dinput_map_state(&snap, &cal_tlcm, &cfg, &out);
    CHECK(out.gas > 0.99f, "standalone T-LCM gas reads 1.0");
    CHECK(out.brake > 0.45f && out.brake < 0.55f, "standalone T-LCM mid brake reads ~0.5");
    CHECK(out.gear_down == 1u && out.gear_up == 1u, "paddle shifters mapped");
    CHECK(out.view == 1u && out.coin == 1u && out.start == 1u, "rim buttons View/Coin/Start mapped");
    CHECK(out.direct_gear == 3u, "TH8A shifter mapped to gear 3");

    /* 4. Explicit Axis & Inversion Overrides */
    WheelConfig ov_cfg = cfg;
    ov_cfg.gas_axis = wheel_dinput_parse_axis("y");
    ov_cfg.invert_gas = wheel_dinput_parse_tristate("false");
    ov_cfg.brake_axis = wheel_dinput_parse_axis("rz");
    ov_cfg.invert_brake = wheel_dinput_parse_tristate("false");
    CHECK(ov_cfg.gas_axis == WHEEL_AXIS_Y && ov_cfg.invert_gas == WHEEL_TRI_OFF, "parsed explicit gas override");
    snap = rest_tm;
    snap.lY = 65535;
    snap.lRz = 0;
    wheel_dinput_map_state(&snap, &cal_tm, &ov_cfg, &out);
    CHECK(out.gas > 0.99f && out.brake < 0.001f, "explicit axis and polarity override works");

    printf("[PASS] test_thrustmaster_wheel_and_pedals\n");
}

} // namespace

int main() {
    if (guest_arena_init("private\\assets\\Jennifer\\Jennifer", "private\\assets\\Jennifer") != 0) {
        fprintf(stderr, "[FATAL] Could not initialize guest arena for tests.\n");
        return 1;
    }

    test_elf_loaded();
    test_guest_heap();
    test_dispatch_lookup();
    test_lifted_bss_roundtrip();
    test_lifted_crc32();
    test_manifest_hook_dipsw();
    test_eeprom_roundtrip();
    test_segaapi_create_buffer();
    test_sega_audio_stereo_and_synth();
    test_xbox_controller_mapping();
    test_jvs_and_freeplay_injection();
    test_thrustmaster_wheel_and_pedals();

    guest_arena_shutdown();

    if (g_failures > 0) {
        fprintf(stderr, "\n%d test(s) FAILED.\n", g_failures);
        return 1;
    }
    printf("\nAll runtime & recomp tests PASSED!\n");
    return 0;
}
