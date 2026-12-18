#pragma once
#include "recomp/cpu_state.h"

#ifdef __cplusplus
extern "C" {
#endif

void hook_amDongleInit(RecompContext* ctx);
void hook_amDongleExit(RecompContext* ctx);
void hook_amDongleReceive(RecompContext* ctx);
void hook_amDongleSend(RecompContext* ctx);
void hook_amDongleIsAvailable(RecompContext* ctx);
void hook_amDongleIsDevelop(RecompContext* ctx);
void hook_amDongleUpdate(RecompContext* ctx);

void hook_ArcadeIsDongleError(RecompContext* ctx);
void hook_ArcadeUpDateDongleStatus(RecompContext* ctx);
void hook_ArcadeIsJvsError(RecompContext* ctx);
void hook_ArcadeServer(RecompContext* ctx);
void hook_ArcadeIdle(RecompContext* ctx);

void hook_amDipswInit(RecompContext* ctx);
void hook_amDipswExit(RecompContext* ctx);
void hook_amDipswGetData(RecompContext* ctx);
void hook_amDipswSetLed(RecompContext* ctx);

void hook_amEepromInit(RecompContext* ctx);
void hook_amEepromExit(RecompContext* ctx);
void hook_amEepromRead(RecompContext* ctx);
void hook_amEepromWrite(RecompContext* ctx);
void hook_amEepromSetWorkaround(RecompContext* ctx);

void hook_amLibIsBasebdAvailable(RecompContext* ctx);
void hook_amJvsInit(RecompContext* ctx);
void hook_amJvsExit(RecompContext* ctx);
void hook_amJvsCheckInit(RecompContext* ctx);
void hook_amJvsGetNodes(RecompContext* ctx);
void hook_amJvsSendRequest(RecompContext* ctx);
void hook_amJvsRecvAcknowledge(RecompContext* ctx);
void hook_amJvsGetSense(RecompContext* ctx);
void hook_hardcomInit(RecompContext* ctx);
void hook_hardcomRecChk(RecompContext* ctx);
void hook_CabinetCtrl_InitDriver(RecompContext* ctx);
void hook_hardacuIsInitEnd(RecompContext* ctx);
void hook_CheckNetwork(RecompContext* ctx);

void hook_kswap_collect(RecompContext* ctx);

void lindbergh_set_save_dir(const char* root_dir);
void lindbergh_set_diag(int enabled);
void lindbergh_eeprom_flush(void);

#ifdef __cplusplus
}
#endif
