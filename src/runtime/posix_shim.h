#pragma once
#include "recomp/cpu_state.h"

#ifdef __cplusplus
extern "C" {
#endif

void posix_shim_set_diag(int enabled);
void recomp_plt_call(RecompContext* ctx, const char* symbol_name);

#ifdef __cplusplus
}
#endif
