#pragma once
#include "recomp/cpu_state.h"

#ifdef __cplusplus
extern "C" {
#endif

void sega_audio_configure(int mute, float master_volume);
void sega_audio_set_diag(int enabled);
void sega_audio_shutdown(void);
int  recomp_try_sega_audio_plt(RecompContext* ctx, const char* sym);

#ifdef __cplusplus
}
#endif
