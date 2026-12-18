#include "runtime/lindbergh_hw.h"
#include "runtime/gl_shim.h"
#include "runtime/input.h"
#include "runtime/guest_mem.h"
#include "recomp/mem.h"

#include <windows.h>
#include <direct.h>
#include <stdio.h>
#include <string.h>

namespace {

constexpr size_t kEepromSize = 8192;
uint8_t g_eeprom[kEepromSize];
bool    g_eeprom_loaded = false;
uint32_t g_jvs_sense = 0;
char    g_save_dir[1024] = ".";
int     g_diag = 0;
uint64_t g_last_diag_frame = UINT64_MAX;

void build_eeprom_path(char* out, size_t cap) {
    snprintf(out, cap, "%s\\resources\\saves\\eeprom.bin", g_save_dir);
}

void ensure_eeprom_loaded() {
    if (g_eeprom_loaded) return;
    g_eeprom_loaded = true;
    memset(g_eeprom, 0xFF, sizeof(g_eeprom));

    char path[1100];
    build_eeprom_path(path, sizeof(path));
    FILE* f = fopen(path, "rb");
    if (f) {
        fread(g_eeprom, 1, sizeof(g_eeprom), f);
        fclose(f);
    }
}

void ensure_jvs_node_caps(RecompContext* ctx) {
    /* Satisfy ReadIO JVS spec checks at 0x8108b6a..0x8108ba8 */
    MEM_W32(ctx, 0x0893be78u, 1u);
    MEM_W8(ctx,  0x0893be7cu, 2u);   /* > 1 players */
    MEM_W8(ctx,  0x0893be7du, 16u);  /* > 0xb buttons */
    MEM_W32(ctx, 0x0893be88u, 1u);
    MEM_W8(ctx,  0x0893be8cu, 8u);   /* > 7 coin bits */
    MEM_W32(ctx, 0x0893bebcu, 1u);
    MEM_W8(ctx,  0x0893bec0u, 8u);   /* > 5 analog channels */
}

void inject_jvs_inputs(RecompContext* ctx) {
    const InputState* in = input_get_state();

    ensure_jvs_node_caps(ctx);

    /* Ensure I/O subsystem reports ready (node count = 1, active = 1) */
    MEM_W32(ctx, 0x08670dc0u, 1u);
    MEM_W32(ctx, 0x08670dc4u, 1u);

    /* Clear JVS error flags */
    uint8_t bd_flags = MEM_R8(ctx, 0x0893bd59u);
    bd_flags &= (uint8_t)~0x03u;
    if (in->test) bd_flags |= 0x02u;
    MEM_W8(ctx, 0x0893bd59u, bd_flags);
    MEM_W8(ctx, 0x0893bed8u, 0x00u);

    /* P1 switch byte 0 (0x893bedc): 0x80=Start, 0x40=Service, 0x20/0x10/0x04/0x08=Gears, 0x02=View */
    uint8_t sw0 = 0u;
    if (in->start)   sw0 |= 0x80u;
    if (in->service) sw0 |= 0x40u;
    if (in->view)    sw0 |= 0x02u;
    if (in->gear == 1) sw0 |= 0x20u;
    else if (in->gear == 2) sw0 |= 0x10u;
    else if (in->gear == 3) sw0 |= 0x04u;
    else if (in->gear == 4) sw0 |= 0x08u;

    MEM_W8(ctx, 0x0893bedcu, sw0);
    MEM_W8(ctx, 0x0893bee0u, 0x00u);
    MEM_W8(ctx, 0x0893bee4u, 0x00u);
    MEM_W8(ctx, 0x0893bee8u, 0x00u);

    /* Analog channels at 0x893beec + ch*6 + 1 */
    MEM_W8(ctx, 0x0893beedu, in->steer); /* ch0: P1 steering */
    MEM_W8(ctx, 0x0893bef3u, in->gas);   /* ch1: P1 gas */
    MEM_W8(ctx, 0x0893bef9u, in->brake); /* ch2: P1 brake */
    MEM_W8(ctx, 0x0893bf05u, 0x80u);     /* ch4: P2 steering center */
    MEM_W8(ctx, 0x0893bf0bu, 0x10u);     /* ch5: P2 gas rest */
    MEM_W8(ctx, 0x0893bf11u, 0x10u);     /* ch6: P2 brake rest */

    MEM_W8(ctx, 0x089498dfu, in->free_play ? 1u : 0u);
    if (in->coin_pulse) {
        uint32_t cflag = MEM_R32(ctx, 0x082743c0u);
        MEM_W32(ctx, 0x082743c0u, cflag | 1u);
        input_consume_coin_pulse();
    }
}

} // namespace

extern "C" {

void lindbergh_set_save_dir(const char* root_dir) {
    if (root_dir && root_dir[0]) {
        strncpy(g_save_dir, root_dir, sizeof(g_save_dir) - 1);
        g_save_dir[sizeof(g_save_dir) - 1] = '\0';
    }
}

void lindbergh_set_diag(int enabled) {
    g_diag = enabled;
}

void lindbergh_eeprom_flush(void) {
    if (!g_eeprom_loaded) return;
    char dir1[1100], dir2[1100], path[1100], tmp_path[1120];
    snprintf(dir1, sizeof(dir1), "%s\\resources", g_save_dir);
    snprintf(dir2, sizeof(dir2), "%s\\resources\\saves", g_save_dir);
    _mkdir(dir1);
    _mkdir(dir2);
    build_eeprom_path(path, sizeof(path));
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    FILE* f = fopen(tmp_path, "wb");
    if (f) {
        size_t written = fwrite(g_eeprom, 1, sizeof(g_eeprom), f);
        fflush(f);
        fclose(f);
        if (written == sizeof(g_eeprom)) {
            if (!MoveFileExA(tmp_path, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                /* Fallback direct write if antivirus/filesystem temporarily locks MoveFileExA */
                FILE* df = fopen(path, "wb");
                if (df) {
                    fwrite(g_eeprom, 1, sizeof(g_eeprom), df);
                    fflush(df);
                    fclose(df);
                }
                DeleteFileA(tmp_path);
            }
        } else {
            DeleteFileA(tmp_path);
        }
    }
}

void hook_amDongleInit(RecompContext* ctx) { ctx->eax = 0; ctx->esp += 4u; }
void hook_amDongleExit(RecompContext* ctx) { ctx->eax = 0; ctx->esp += 4u; }

void hook_amDongleReceive(RecompContext* ctx) {
    /* amDongleReceive(void) returns 1 received byte (0..255) in eax, or <0 on error */
    ctx->eax = 0;
    ctx->esp += 4u;
}

void hook_amDongleSend(RecompContext* ctx)        { ctx->eax = 0; ctx->esp += 4u; }
void hook_amDongleIsAvailable(RecompContext* ctx) { ctx->eax = 1u; ctx->esp += 4u; }
void hook_amDongleIsDevelop(RecompContext* ctx)   { ctx->eax = 0u; ctx->esp += 4u; }
void hook_amDongleUpdate(RecompContext* ctx)      { ctx->eax = 0u; ctx->esp += 4u; }

void hook_ArcadeIsDongleError(RecompContext* ctx)      { ctx->eax = 0u; ctx->esp += 4u; }
void hook_ArcadeUpDateDongleStatus(RecompContext* ctx) { ctx->eax = 1u; ctx->esp += 4u; }
void hook_ArcadeIsJvsError(RecompContext* ctx)         { ctx->eax = 0u; ctx->esp += 4u; }

void hook_ArcadeServer(RecompContext* ctx) {
    gl_shim_pump_messages();
    inject_jvs_inputs(ctx);
    if (g_diag) {
        uint64_t fc = gl_shim_get_frame_count();
        if (fc != g_last_diag_frame && (fc % 30u) == 0u) {
            g_last_diag_frame = fc;
            uint32_t mode = MEM_R32(ctx, 0x08303cf4u);
            uint32_t sys_state = MEM_R32(ctx, 0x08303d2cu);
            fprintf(stderr, "[DIAG] frame=%llu mode=%u sys_state=%u snd_ready=%u\n",
                    (unsigned long long)fc, mode, sys_state, MEM_R32(ctx, 0x085a6240u));
            if (sys_state == 3u) {
                uint32_t uf_name_va = MEM_R32(ctx, 0x086ec38cu);
                const char* uf_name = uf_name_va ? reinterpret_cast<const char*>(MEM_PTR(ctx, uf_name_va)) : "(none)";
                fprintf(stderr, "       xst[0,33,3,2c,22,47]=%u,%u,%u,%u,%u,%u spr[2c,33,22,47]=%u,%u,%u,%u xst_tex=%u uf=%u/%u '%s'\n",
                        MEM_R32(ctx, 0x08371f40u + 0x00u * 0x2cu + 0x14u),
                        MEM_R32(ctx, 0x08371f40u + 0x33u * 0x2cu + 0x14u),
                        MEM_R32(ctx, 0x08371f40u + 0x03u * 0x2cu + 0x14u),
                        MEM_R32(ctx, 0x08371f40u + 0x2cu * 0x2cu + 0x14u),
                        MEM_R32(ctx, 0x08371f40u + 0x22u * 0x2cu + 0x14u),
                        MEM_R32(ctx, 0x08371f40u + 0x47u * 0x2cu + 0x14u),
                        MEM_R32(ctx, 0x0836e880u + (0x2cu - 0x20u) * 0x10u + 4u),
                        MEM_R32(ctx, 0x0836e880u + (0x33u - 0x20u) * 0x10u + 4u),
                        MEM_R32(ctx, 0x0836e880u + (0x22u - 0x20u) * 0x10u + 4u),
                        MEM_R32(ctx, 0x0836e880u + (0x47u - 0x20u) * 0x10u + 4u),
                        MEM_R32(ctx, 0x085a9640u),
                        MEM_R32(ctx, 0x086ec380u),
                        MEM_R32(ctx, 0x086ec388u),
                        uf_name);
                fprintf(stderr, "       gz_st=%u gz_ret=%d rf_st=%u cnt=%u limit=%.2f nolim=%u avail_in=%u avail_out=%u tot_out=%u qpc0=%llu\n",
                        MEM_R32(ctx, 0x0870b4c4u), (int32_t)MEM_R32(ctx, 0x0870b4c8u),
                        MEM_R32(ctx, 0x086ec440u), MEM_R32(ctx, 0x086ec428u),
                        MEM_RF32(ctx, 0x086ec430u), MEM_R32(ctx, 0x086ec43cu),
                        MEM_R32(ctx, 0x0870b484u), MEM_R32(ctx, 0x0870b490u),
                        MEM_R32(ctx, 0x0870b494u), (unsigned long long)MEM_R64(ctx, 0x0870d408u));
            }
        }
    }
    ctx->eax = 0u;
    ctx->esp += 4u;
}

void hook_ArcadeIdle(RecompContext* ctx) {
    gl_shim_pump_messages();
    inject_jvs_inputs(ctx);
    ctx->eax = 0u;
    ctx->esp += 4u;
}

void hook_amDipswInit(RecompContext* ctx) { ctx->eax = 0u; ctx->esp += 4u; }
void hook_amDipswExit(RecompContext* ctx) { ctx->eax = 0u; ctx->esp += 4u; }

void hook_amDipswGetData(RecompContext* ctx) {
    uint32_t out_va = MEM_R32(ctx, ctx->esp + 4u);
    /* Caller inverts (*out) with NOT; 0xFF -> all DIP switches OFF (31kHz/VGA normal mode) */
    if (out_va) {
        MEM_W8(ctx, out_va, 0xFFu);
    }
    ctx->eax = 0u;
    ctx->esp += 4u;
}

void hook_amDipswSetLed(RecompContext* ctx) { ctx->eax = 0u; ctx->esp += 4u; }

void hook_amEepromInit(RecompContext* ctx) {
    ensure_eeprom_loaded();
    MEM_W32(ctx, 0x0896a0ecu, 1u); /* initialized flag */
    ctx->eax = 0u;
    ctx->esp += 4u;
}

void hook_amEepromExit(RecompContext* ctx) {
    lindbergh_eeprom_flush();
    ctx->eax = 0u;
    ctx->esp += 4u;
}

void hook_amEepromRead(RecompContext* ctx) {
    ensure_eeprom_loaded();
    uint16_t addr = (uint16_t)MEM_R32(ctx, ctx->esp + 4u);
    uint32_t dst_va = MEM_R32(ctx, ctx->esp + 8u);
    uint32_t len = MEM_R32(ctx, ctx->esp + 12u);
    if (dst_va && len > 0) {
        uint32_t a = addr % kEepromSize;
        uint32_t n = (a + len <= kEepromSize) ? len : (uint32_t)(kEepromSize - a);
        memcpy(MEM_PTR(ctx, dst_va), g_eeprom + a, n);
    }
    ctx->eax = 0u;
    ctx->esp += 4u;
}

void hook_amEepromWrite(RecompContext* ctx) {
    ensure_eeprom_loaded();
    uint32_t src_va = MEM_R32(ctx, ctx->esp + 4u);
    uint16_t addr = (uint16_t)MEM_R32(ctx, ctx->esp + 8u);
    uint32_t len = MEM_R32(ctx, ctx->esp + 12u);
    if (src_va && len > 0) {
        uint32_t a = addr % kEepromSize;
        uint32_t n = (a + len <= kEepromSize) ? len : (uint32_t)(kEepromSize - a);
        memcpy(g_eeprom + a, MEM_PTR(ctx, src_va), n);
        lindbergh_eeprom_flush();
    }
    ctx->eax = 0u;
    ctx->esp += 4u;
}

void hook_amEepromSetWorkaround(RecompContext* ctx) {
    ctx->eax = 0u;
    ctx->esp += 4u;
}

void hook_amLibIsBasebdAvailable(RecompContext* ctx) {
    MEM_W32(ctx, 0x0896a660u, 1u);
    MEM_W32(ctx, 0x0896a66cu, 1u);
    ctx->eax = 1u;
    ctx->esp += 4u;
}

void hook_amJvsInit(RecompContext* ctx) {
    g_jvs_sense = 1u;
    ensure_jvs_node_caps(ctx);
    ctx->eax = 0u;
    ctx->esp += 4u;
}
void hook_amJvsExit(RecompContext* ctx)      { ctx->eax = 0u; ctx->esp += 4u; }
void hook_amJvsCheckInit(RecompContext* ctx) { ctx->eax = 1u; ctx->esp += 4u; }
void hook_amJvsGetNodes(RecompContext* ctx)  { ctx->eax = 1u; ctx->esp += 4u; }
void hook_amJvsSendRequest(RecompContext* ctx) { ctx->eax = 0u; ctx->esp += 4u; }

void hook_amJvsRecvAcknowledge(RecompContext* ctx) {
    uint32_t out_va = MEM_R32(ctx, ctx->esp + 8u);
    if (out_va) {
        MEM_W8(ctx, out_va + 0u, 1u);
        MEM_W8(ctx, out_va + 1u, 1u);
    }
    ctx->eax = 0u;
    ctx->esp += 4u;
}

void hook_amJvsGetSense(RecompContext* ctx) { ctx->eax = g_jvs_sense ? 2u : 0u; ctx->esp += 4u; }
void hook_hardcomInit(RecompContext* ctx)   { ctx->eax = 0u; ctx->esp += 4u; }
void hook_hardcomRecChk(RecompContext* ctx) { ctx->eax = 0u; ctx->esp += 4u; }

void hook_CabinetCtrl_InitDriver(RecompContext* ctx) {
    MEM_W32(ctx, 0x0866d460u, 0xbu);
    MEM_W32(ctx, 0x0866d42cu, 0u);
    ctx->eax = 1u;
    ctx->esp += 4u;
}

void hook_hardacuIsInitEnd(RecompContext* ctx) {
    ctx->eax = 1u;
    ctx->esp += 4u;
}

void hook_CheckNetwork(RecompContext* ctx) {
    ctx->eax = 1u;
    ctx->esp += 4u;
}

void hook_kswap_collect(RecompContext* ctx) { ctx->eax = 0u; ctx->esp += 4u; }

uint8_t  recomp_port_in8(RecompContext* ctx, uint16_t port)  { (void)ctx; (void)port; return 0xFFu; }
uint16_t recomp_port_in16(RecompContext* ctx, uint16_t port) { (void)ctx; (void)port; return 0xFFFFu; }
uint32_t recomp_port_in32(RecompContext* ctx, uint16_t port) { (void)ctx; (void)port; return 0xFFFFFFFFu; }
void recomp_port_out8(RecompContext* ctx, uint16_t port, uint8_t val)   { (void)ctx; (void)port; (void)val; }
void recomp_port_out16(RecompContext* ctx, uint16_t port, uint16_t val) { (void)ctx; (void)port; (void)val; }
void recomp_port_out32(RecompContext* ctx, uint16_t port, uint32_t val) { (void)ctx; (void)port; (void)val; }

} // extern "C"
