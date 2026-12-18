#pragma once
#include "recomp/cpu_state.h"

#ifdef __cplusplus
extern "C" {
#endif

void gl_shim_set_headless(int headless);
void gl_shim_set_debug(int enabled);
void gl_shim_set_bloom(float strength);
void gl_shim_set_aspect_mode(int mode); /* 0 = auto, 1 = fit (5:3), 2 = stretch */
void gl_shim_configure(int width, int height, int fullscreen, int vsync,
                       int max_frames, int capture_frame, const char* capture_path);
void gl_shim_add_capture_frame(int frame, const char* path);
uint64_t gl_shim_get_frame_count(void);
void gl_shim_pump_messages(void);
void gl_shim_shutdown(void);
int  recomp_try_gl_plt(RecompContext* ctx, const char* sym);

#ifdef __cplusplus
}
#endif
