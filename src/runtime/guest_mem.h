#pragma once
#include <stdint.h>
#include <stddef.h>
#include "recomp/cpu_state.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GUEST_STUB_BASE   0x09000000u
#define GUEST_STDIN_VA    0x09000004u
#define GUEST_STDOUT_VA   0x09000008u
#define GUEST_STDERR_VA   0x09000010u

#define GUEST_HEAP_BASE   0x10000000u
#define GUEST_HEAP_SIZE   0x18000000u  /* 384 MiB */
#define GUEST_STACK_BASE  0x7F000000u
#define GUEST_STACK_SIZE  0x00FF0000u  /* ~16 MiB */

typedef struct GuestRuntime {
    uint8_t* arena;
    int      initialized;
    char     elf_path[1024];
    char     assets_dir[1024];
    char     disk0_dir[1024];
    char     jennifer_dir[1024];
    char     guest_cwd[1024];
    char     save_dir[1024];
} GuestRuntime;

extern GuestRuntime g_runtime;

int  guest_arena_init(const char* elf_path, const char* jennifer_dir);
void guest_arena_shutdown(void);

void guest_context_init(RecompContext* ctx);

/* Guest 32-bit heap allocator */
uint32_t guest_malloc(uint32_t size);
uint32_t guest_calloc(uint32_t count, uint32_t size);
uint32_t guest_realloc(uint32_t ptr, uint32_t size);
void     guest_free(uint32_t ptr);

/* Guest string / path helpers */
uint32_t guest_alloc_cstr(const char* s);
void     guest_set_save_dir(const char* dir);
int      guest_chdir(const char* guest_path);
void     guest_resolve_path(const char* guest_path, char* out_win_path, size_t out_cap);

#ifdef __cplusplus
}
#endif
