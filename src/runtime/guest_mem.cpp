#include "runtime/guest_mem.h"
#include "image_meta.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mutex>

GuestRuntime g_runtime = {};

namespace {

constexpr uint64_t kArenaBytes = 0x100000000ULL;
constexpr uint32_t kBlockMagic = 0x47485042u; /* 'GHPB' */

struct HeapBlock {
    uint32_t magic;
    uint32_t size;      /* payload size */
    uint32_t free_flag; /* 1 = free, 0 = allocated */
    uint32_t next;      /* guest VA of next block or 0 */
};

std::mutex g_heap_mutex;
uint32_t g_heap_head = 0;
uint32_t g_heap_committed_end = 0;

bool commit_guest_range(uint32_t va, uint32_t size) {
    if (!g_runtime.arena || size == 0) return false;
    uint64_t start = (uint64_t)va & ~0xFFFULL;
    uint64_t end = ((uint64_t)va + (uint64_t)size + 0xFFFULL) & ~0xFFFULL;
    if (end > kArenaBytes) return false;
    void* res = VirtualAlloc(g_runtime.arena + start, (SIZE_T)(end - start), MEM_COMMIT, PAGE_READWRITE);
    return res != nullptr;
}

uint32_t align16(uint32_t v) {
    return (v + 15u) & ~15u;
}

HeapBlock* block_ptr(uint32_t va) {
    return reinterpret_cast<HeapBlock*>(g_runtime.arena + (uint64_t)va);
}

void init_heap() {
    commit_guest_range(GUEST_HEAP_BASE, 0x04000000u); /* pre-commit 64 MiB */
    g_heap_committed_end = GUEST_HEAP_BASE + 0x04000000u;
    g_heap_head = GUEST_HEAP_BASE;
    HeapBlock* head = block_ptr(g_heap_head);
    head->magic = kBlockMagic;
    head->size = GUEST_HEAP_SIZE - (uint32_t)sizeof(HeapBlock);
    head->free_flag = 1u;
    head->next = 0u;
}

void apply_dyn_relocs() {
    for (size_t i = 0; i < JENNIFER_RELOC_COUNT; ++i) {
        const auto& r = kJenniferDynRelocs[i];
        if (strcmp(r.name, "stderr") == 0) {
            uint32_t val = GUEST_STDERR_VA;
            memcpy(g_runtime.arena + r.offset, &val, 4);
        } else if (strcmp(r.name, "stdout") == 0) {
            uint32_t val = GUEST_STDOUT_VA;
            memcpy(g_runtime.arena + r.offset, &val, 4);
        } else if (strcmp(r.name, "glutBitmap9By15") == 0) {
            uint32_t val = 0x09000100u;
            memcpy(g_runtime.arena + r.offset, &val, 4);
        }
    }
}

} // namespace

int guest_arena_init(const char* elf_path, const char* jennifer_dir) {
    if (g_runtime.initialized) {
        return 0;
    }

    g_runtime.arena = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, (SIZE_T)kArenaBytes, MEM_RESERVE, PAGE_NOACCESS));
    if (!g_runtime.arena) {
        fprintf(stderr, "[ERROR] VirtualAlloc(4 GiB) failed (err=%lu)\n", GetLastError());
        return -1;
    }

    /* Commit stub page, stack, and initial heap */
    if (!commit_guest_range(GUEST_STUB_BASE, 0x00010000u)) return -2;
    if (!commit_guest_range(GUEST_STACK_BASE, GUEST_STACK_SIZE)) return -3;
    init_heap();

    /* Load & validate ELF32 x86 image before mapping PT_LOAD segments */
    FILE* f = fopen(elf_path, "rb");
    if (!f) {
        fprintf(stderr, "[ERROR] Cannot open ELF image: %s\n", elf_path);
        return -4;
    }

    uint8_t ehdr[32] = {};
    if (fread(ehdr, 1, sizeof(ehdr), f) != sizeof(ehdr) ||
        ehdr[0] != 0x7Fu || ehdr[1] != 'E' || ehdr[2] != 'L' || ehdr[3] != 'F' ||
        ehdr[4] != 1u /* ELFCLASS32 */ || ehdr[5] != 1u /* ELFDATA2LSB */) {
        fclose(f);
        fprintf(stderr, "[ERROR] Invalid or encrypted ELF32 image (expected decrypted 32-bit OutRun 2 SP SDX 1.003 'Jennifer'): %s\n", elf_path);
        return -7;
    }
    uint16_t e_machine = 0;
    uint32_t e_entry = 0;
    memcpy(&e_machine, ehdr + 18, 2);
    memcpy(&e_entry, ehdr + 24, 4);
    if (e_machine != 3u /* EM_386 */ || e_entry != JENNIFER_ENTRY_VA) {
        fclose(f);
        fprintf(stderr, "[ERROR] ELF revision mismatch in '%s' (machine=%u entry=0x%08x, expected EM_386 entry=0x%08x for OutRun 2 SP SDX 1.003)\n",
                elf_path, (unsigned)e_machine, e_entry, (unsigned)JENNIFER_ENTRY_VA);
        return -8;
    }

    for (size_t i = 0; i < JENNIFER_SEG_COUNT; ++i) {
        const auto& seg = kJenniferSegments[i];
        if (!commit_guest_range(seg.vaddr, seg.memsz)) {
            fclose(f);
            fprintf(stderr, "[ERROR] Failed to commit ELF segment 0x%08x (%u bytes)\n", seg.vaddr, seg.memsz);
            return -5;
        }
        memset(g_runtime.arena + seg.vaddr, 0, seg.memsz);
        if (seg.filesz > 0) {
            fseek(f, (long)seg.offset, SEEK_SET);
            size_t got = fread(g_runtime.arena + seg.vaddr, 1, seg.filesz, f);
            if (got != seg.filesz) {
                fclose(f);
                fprintf(stderr, "[ERROR] Short read loading segment %zu\n", i);
                return -6;
            }
        }
    }
    fclose(f);

    apply_dyn_relocs();

    strncpy(g_runtime.elf_path, elf_path, sizeof(g_runtime.elf_path) - 1);
    if (jennifer_dir && jennifer_dir[0]) {
        strncpy(g_runtime.jennifer_dir, jennifer_dir, sizeof(g_runtime.jennifer_dir) - 1);
    } else {
        strncpy(g_runtime.jennifer_dir, ".", sizeof(g_runtime.jennifer_dir) - 1);
    }
    if (!GetFullPathNameA(g_runtime.jennifer_dir, sizeof(g_runtime.guest_cwd), g_runtime.guest_cwd, nullptr)) {
        strncpy(g_runtime.guest_cwd, g_runtime.jennifer_dir, sizeof(g_runtime.guest_cwd) - 1);
    }
    g_runtime.initialized = 1;
    return 0;
}

void guest_arena_shutdown(void) {
    std::lock_guard<std::mutex> lock(g_heap_mutex);
    if (g_runtime.arena) {
        VirtualFree(g_runtime.arena, 0, MEM_RELEASE);
        g_runtime.arena = nullptr;
    }
    g_heap_head = 0;
    g_heap_committed_end = 0;
    g_runtime.initialized = 0;
}

void guest_context_init(RecompContext* ctx) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->mem = g_runtime.arena;
    ctx->esp = GUEST_STACK_BASE + GUEST_STACK_SIZE - 0x1000u;
    ctx->ebp = ctx->esp;
    ctx->fpu_cw = 0x037Fu;
}

namespace {

uint32_t guest_malloc_unlocked(uint32_t size) {
    if (!g_runtime.arena) return 0;
    if (size == 0) size = 16u;
    if (size > GUEST_HEAP_SIZE - 64u) return 0;
    uint32_t req = align16(size);

    uint32_t cur_va = g_heap_head;
    while (cur_va != 0) {
        HeapBlock* blk = block_ptr(cur_va);
        if (blk->magic != kBlockMagic) return 0;
        if (blk->free_flag && blk->size >= req) {
            uint32_t payload_va = cur_va + (uint32_t)sizeof(HeapBlock);
            uint64_t needed_end64 = (uint64_t)payload_va + (uint64_t)req + (uint64_t)sizeof(HeapBlock);
            if (needed_end64 > (uint64_t)GUEST_HEAP_BASE + (uint64_t)GUEST_HEAP_SIZE) {
                return 0;
            }
            uint32_t needed_end = (uint32_t)needed_end64;
            if (needed_end > g_heap_committed_end) {
                uint64_t grow64 = (uint64_t)(needed_end - g_heap_committed_end) + 0x01000000ULL;
                uint64_t max_grow = ((uint64_t)GUEST_HEAP_BASE + (uint64_t)GUEST_HEAP_SIZE) - (uint64_t)g_heap_committed_end;
                uint32_t grow = (grow64 > max_grow) ? (uint32_t)max_grow : align16((uint32_t)grow64);
                if (grow == 0 || !commit_guest_range(g_heap_committed_end, grow)) {
                    return 0;
                }
                g_heap_committed_end += grow;
            }
            if (blk->size >= req + (uint32_t)sizeof(HeapBlock) + 16u) {
                uint32_t next_va = payload_va + req;
                HeapBlock* nxt = block_ptr(next_va);
                nxt->magic = kBlockMagic;
                nxt->size = blk->size - req - (uint32_t)sizeof(HeapBlock);
                nxt->free_flag = 1u;
                nxt->next = blk->next;
                blk->size = req;
                blk->next = next_va;
            }
            blk->free_flag = 0u;
            return payload_va;
        }
        cur_va = blk->next;
    }
    return 0;
}

void guest_free_unlocked(uint32_t ptr) {
    if (!g_runtime.arena ||
        ptr < GUEST_HEAP_BASE + sizeof(HeapBlock) ||
        ptr >= GUEST_HEAP_BASE + GUEST_HEAP_SIZE) {
        return;
    }
    uint32_t blk_va = ptr - (uint32_t)sizeof(HeapBlock);
    HeapBlock* blk = block_ptr(blk_va);
    if (blk->magic != kBlockMagic || blk->free_flag) return;
    blk->free_flag = 1u;

    /* Coalesce contiguous free blocks */
    uint32_t cur_va = g_heap_head;
    while (cur_va != 0) {
        HeapBlock* c = block_ptr(cur_va);
        if (c->magic != kBlockMagic) break;
        if (c->free_flag && c->next != 0) {
            HeapBlock* n = block_ptr(c->next);
            if (n->magic == kBlockMagic && n->free_flag) {
                c->size += (uint32_t)sizeof(HeapBlock) + n->size;
                c->next = n->next;
                continue;
            }
        }
        cur_va = c->next;
    }
}

} // namespace

uint32_t guest_malloc(uint32_t size) {
    std::lock_guard<std::mutex> lock(g_heap_mutex);
    return guest_malloc_unlocked(size);
}

uint32_t guest_calloc(uint32_t count, uint32_t size) {
    uint64_t total = (uint64_t)count * (uint64_t)size;
    if (total > (uint64_t)(GUEST_HEAP_SIZE - 64u)) return 0;
    uint32_t ptr = guest_malloc((uint32_t)total);
    if (ptr) {
        uint32_t clr = (total > 0) ? (uint32_t)total : 16u;
        memset(g_runtime.arena + ptr, 0, (size_t)clr);
    }
    return ptr;
}

void guest_free(uint32_t ptr) {
    std::lock_guard<std::mutex> lock(g_heap_mutex);
    guest_free_unlocked(ptr);
}

uint32_t guest_realloc(uint32_t ptr, uint32_t size) {
    if (ptr == 0) return guest_malloc(size);
    if (size == 0) {
        guest_free(ptr);
        return 0;
    }
    if (size > GUEST_HEAP_SIZE - 64u) return 0;
    if (ptr < GUEST_HEAP_BASE + sizeof(HeapBlock) || ptr >= GUEST_HEAP_BASE + GUEST_HEAP_SIZE) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(g_heap_mutex);
    HeapBlock* blk = block_ptr(ptr - (uint32_t)sizeof(HeapBlock));
    if (blk->magic != kBlockMagic || blk->free_flag) return 0;
    uint32_t old_size = blk->size;
    if (old_size >= size) return ptr;
    uint32_t np = guest_malloc_unlocked(size);
    if (np) {
        memcpy(g_runtime.arena + np, g_runtime.arena + ptr, old_size);
        guest_free_unlocked(ptr);
    }
    return np;
}

uint32_t guest_alloc_cstr(const char* s) {
    if (!s) return 0;
    size_t len = strlen(s) + 1;
    uint32_t va = guest_malloc((uint32_t)len);
    if (va) memcpy(g_runtime.arena + va, s, len);
    return va;
}

static void to_backslashes(char* s) {
    for (; *s; ++s) {
        if (*s == '/') *s = '\\';
    }
}

int guest_chdir(const char* guest_path) {
    if (!guest_path || !guest_path[0]) return -1;
    char raw[1024];
    if (strncmp(guest_path, "/disk0/Jennifer/", 16) == 0) {
        snprintf(raw, sizeof(raw), "%s\\%s", g_runtime.jennifer_dir, guest_path + 16);
    } else if (strcmp(guest_path, "/disk0/Jennifer") == 0) {
        snprintf(raw, sizeof(raw), "%s", g_runtime.jennifer_dir);
    } else if (strncmp(guest_path, "/disk0/", 7) == 0) {
        const char* d0 = g_runtime.disk0_dir[0] ? g_runtime.disk0_dir : g_runtime.jennifer_dir;
        snprintf(raw, sizeof(raw), "%s\\%s", d0, guest_path + 7);
    } else if (guest_path[0] == '/' || guest_path[0] == '\\' || (guest_path[0] && guest_path[1] == ':')) {
        snprintf(raw, sizeof(raw), "%s", guest_path);
    } else {
        const char* base = g_runtime.guest_cwd[0] ? g_runtime.guest_cwd : g_runtime.jennifer_dir;
        snprintf(raw, sizeof(raw), "%s\\%s", base, guest_path);
    }
    to_backslashes(raw);

    char norm[1024];
    if (!GetFullPathNameA(raw, sizeof(norm), norm, nullptr)) {
        return -1;
    }
    size_t nlen = strlen(norm);
    while (nlen > 3 && norm[nlen - 1] == '\\') {
        norm[--nlen] = '\0';
    }
    DWORD attr = GetFileAttributesA(norm);
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        return -1;
    }
    strncpy(g_runtime.guest_cwd, norm, sizeof(g_runtime.guest_cwd) - 1);
    g_runtime.guest_cwd[sizeof(g_runtime.guest_cwd) - 1] = '\0';
    return 0;
}

void guest_set_save_dir(const char* dir) {
    if (dir && dir[0]) {
        strncpy(g_runtime.save_dir, dir, sizeof(g_runtime.save_dir) - 1);
        g_runtime.save_dir[sizeof(g_runtime.save_dir) - 1] = '\0';
    }
}

void guest_resolve_path(const char* guest_path, char* out_win_path, size_t out_cap) {
    if (!guest_path || !out_win_path || out_cap == 0) return;

    const char* rel = guest_path;
    const char* save_base = g_runtime.save_dir[0] ? g_runtime.save_dir : ".";
    if (strncmp(rel, "/home/disk1/", 12) == 0) {
        snprintf(out_win_path, out_cap, "%s\\resources\\saves\\disk1\\%s", save_base, rel + 12);
        to_backslashes(out_win_path);
        return;
    } else if (strcmp(rel, "/home/disk1") == 0) {
        snprintf(out_win_path, out_cap, "%s\\resources\\saves\\disk1", save_base);
        to_backslashes(out_win_path);
        return;
    } else if (strncmp(rel, "/disk1/", 7) == 0) {
        snprintf(out_win_path, out_cap, "%s\\resources\\saves\\disk1\\%s", save_base, rel + 7);
        to_backslashes(out_win_path);
        return;
    } else if (strcmp(rel, "/disk1") == 0) {
        snprintf(out_win_path, out_cap, "%s\\resources\\saves\\disk1", save_base);
        to_backslashes(out_win_path);
        return;
    } else if (strncmp(rel, "/tmp/", 5) == 0) {
        snprintf(out_win_path, out_cap, "%s\\resources\\saves\\tmp\\%s", save_base, rel + 5);
        to_backslashes(out_win_path);
        return;
    } else if (strcmp(rel, "/tmp") == 0) {
        snprintf(out_win_path, out_cap, "%s\\resources\\saves\\tmp", save_base);
        to_backslashes(out_win_path);
        return;
    } else if (strncmp(rel, "/disk0/Jennifer/", 16) == 0) {
        rel += 16;
    } else if (strncmp(rel, "/disk0/", 7) == 0) {
        snprintf(out_win_path, out_cap, "%s\\%s",
                 g_runtime.disk0_dir[0] ? g_runtime.disk0_dir : g_runtime.jennifer_dir,
                 rel + 7);
        to_backslashes(out_win_path);
        return;
    } else if (strncmp(rel, "./", 2) == 0) {
        rel += 2;
    }

    if (rel[0] == '/' || (rel[0] && rel[1] == ':')) {
        snprintf(out_win_path, out_cap, "%s", rel);
        to_backslashes(out_win_path);
        return;
    }

    const char* cwd = g_runtime.guest_cwd[0] ? g_runtime.guest_cwd : g_runtime.jennifer_dir;
    char raw[1024], cand[1024];
    snprintf(raw, sizeof(raw), "%s\\%s", cwd, rel);
    to_backslashes(raw);
    if (!GetFullPathNameA(raw, sizeof(cand), cand, nullptr)) {
        snprintf(cand, sizeof(cand), "%s", raw);
    }
    if (GetFileAttributesA(cand) != INVALID_FILE_ATTRIBUTES) {
        snprintf(out_win_path, out_cap, "%s", cand);
        return;
    }

    char jfallback[1024];
    snprintf(jfallback, sizeof(jfallback), "%s\\%s", g_runtime.jennifer_dir, rel);
    to_backslashes(jfallback);
    if (GetFileAttributesA(jfallback) != INVALID_FILE_ATTRIBUTES) {
        snprintf(out_win_path, out_cap, "%s", jfallback);
        return;
    }

    char fallback[1024];
    snprintf(fallback, sizeof(fallback), "private\\assets\\Jennifer\\%s", rel);
    to_backslashes(fallback);
    if (GetFileAttributesA(fallback) != INVALID_FILE_ATTRIBUTES) {
        snprintf(out_win_path, out_cap, "%s", fallback);
        return;
    }

    snprintf(out_win_path, out_cap, "%s", cand);
}
