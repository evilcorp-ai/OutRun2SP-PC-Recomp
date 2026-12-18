#include "runtime/posix_shim.h"
#include "runtime/plt_dispatch.h"
#include "runtime/guest_mem.h"
#include "runtime/gl_shim.h"
#include "runtime/sega_audio.h"
#include "runtime/lindbergh_hw.h"
#include "recomp/dispatch.h"
#include "recomp/mem.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mmsystem.h>
#include <direct.h>
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

inline uint32_t arg_u32(const RecompContext* c, int i) { return MEM_R32(c, c->esp + 4u + (uint32_t)i * 4u); }
inline int32_t  arg_i32(const RecompContext* c, int i) { return (int32_t)arg_u32(c, i); }
inline float    arg_f32(const RecompContext* c, int i) { return MEM_RF32(c, c->esp + 4u + (uint32_t)i * 4u); }
inline double   arg_f64_at(const RecompContext* c, uint32_t off) { return MEM_RF64(c, c->esp + 4u + off); }
inline const char* arg_cstr(const RecompContext* c, int i) {
    uint32_t va = arg_u32(c, i);
    return va ? reinterpret_cast<const char*>(MEM_PTR(c, va)) : nullptr;
}
inline void* arg_ptr(const RecompContext* c, int i) {
    uint32_t va = arg_u32(c, i);
    return va ? MEM_PTR(c, va) : nullptr;
}

/* --- Guest FILE* registry --- */
std::mutex g_io_mutex;
uint32_t g_next_file_va = 0x09001000u;
std::unordered_map<uint32_t, FILE*> g_files;

FILE* resolve_guest_file(uint32_t va) {
    if (va == GUEST_STDIN_VA) return stdin;
    if (va == GUEST_STDOUT_VA) return stdout;
    if (va == GUEST_STDERR_VA) return stderr;
    std::lock_guard<std::mutex> lock(g_io_mutex);
    auto it = g_files.find(va);
    return (it != g_files.end()) ? it->second : nullptr;
}

uint32_t register_guest_file(FILE* f) {
    if (!f) return 0;
    std::lock_guard<std::mutex> lock(g_io_mutex);
    uint32_t va = g_next_file_va;
    g_next_file_va += 4u;
    g_files[va] = f;
    return va;
}

void ensure_dir_tree(const char* dir_path) {
    if (!dir_path || !dir_path[0]) return;
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", dir_path);
    size_t len = strlen(tmp);
    while (len > 3 && (tmp[len - 1] == '\\' || tmp[len - 1] == '/')) {
        tmp[--len] = '\0';
    }
    for (char* p = tmp + 1; *p; ++p) {
        if (*p == '\\' || *p == '/') {
            if (p[-1] == ':') continue;
            char saved = *p;
            *p = '\0';
            _mkdir(tmp);
            *p = saved;
        }
    }
    _mkdir(tmp);
}

void ensure_parent_dirs(const char* file_path) {
    if (!file_path || !file_path[0]) return;
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", file_path);
    char* slash = strrchr(tmp, '\\');
    char* fslash = strrchr(tmp, '/');
    if (fslash && (!slash || fslash > slash)) slash = fslash;
    if (slash) {
        *slash = '\0';
        ensure_dir_tree(tmp);
    }
}

/* --- Guest DIR* registry --- */
struct GuestDir {
    HANDLE find_handle = INVALID_HANDLE_VALUE;
    WIN32_FIND_DATAA fdata = {};
    bool first = true;
    uint32_t dirent_va = 0;
};
uint32_t g_next_dir_va = 0x09004000u;
std::unordered_map<uint32_t, GuestDir*> g_dirs;

/* --- Guest POSIX threads & sync --- */
struct GuestMutex {
    std::recursive_mutex mtx;
};
struct GuestCond {
    std::condition_variable_any cv;
};
struct GuestSem {
    HANDLE handle = nullptr;
};
struct GuestThread {
    std::thread th;
    uint32_t ret_val = 0;
};

std::mutex g_sync_mutex;
uint32_t g_next_sync_id = 1u;
std::atomic<uint32_t> g_next_thread_slot{1};
thread_local uint32_t tl_guest_tid = 0x10000u;
std::unordered_map<uint32_t, GuestMutex*>  g_mutexes;
std::unordered_map<uint32_t, GuestCond*>   g_conds;
std::unordered_map<uint32_t, GuestSem*>    g_sems;
std::unordered_map<uint32_t, GuestThread*> g_threads;

void run_guest_thread_seh(RecompContext* tctx, uint32_t fn_va) {
    __try {
        recomp_invoke_va(tctx, fn_va);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        fprintf(stderr, "[THREAD SEH] Exception 0x%08lx in guest thread fn=0x%08x esp=0x%08x\n",
                GetExceptionCode(), fn_va, tctx->esp);
    }
}

GuestMutex* get_or_init_mutex(RecompContext* ctx, uint32_t m_va) {
    if (!m_va) return nullptr;
    std::lock_guard<std::mutex> lk(g_sync_mutex);
    uint32_t id = MEM_R32(ctx, m_va);
    auto it = g_mutexes.find(id);
    if (it != g_mutexes.end()) return it->second;
    uint32_t nid = g_next_sync_id++;
    GuestMutex* gm = new GuestMutex();
    g_mutexes[nid] = gm;
    MEM_W32(ctx, m_va, nid);
    return gm;
}

GuestCond* get_or_init_cond(RecompContext* ctx, uint32_t c_va) {
    if (!c_va) return nullptr;
    std::lock_guard<std::mutex> lk(g_sync_mutex);
    uint32_t id = MEM_R32(ctx, c_va);
    auto it = g_conds.find(id);
    if (it != g_conds.end()) return it->second;
    uint32_t nid = g_next_sync_id++;
    GuestCond* gc = new GuestCond();
    g_conds[nid] = gc;
    MEM_W32(ctx, c_va, nid);
    return gc;
}

/* --- Guest printf/vsnprintf reading directly from guest 32-bit va_list --- */
int guest_vsnprintf(RecompContext* ctx, char* dst, size_t cap, const char* fmt, uint32_t valist_va) {
    if (!fmt) {
        if (dst && cap) dst[0] = '\0';
        return 0;
    }
    std::string out;
    uint32_t cur = valist_va;

    auto next_u32 = [&]() -> uint32_t {
        uint32_t v = MEM_R32(ctx, cur);
        cur += 4u;
        return v;
    };
    auto next_u64 = [&]() -> uint64_t {
        uint64_t v = MEM_R64(ctx, cur);
        cur += 8u;
        return v;
    };
    auto next_f64 = [&]() -> double {
        double v = MEM_RF64(ctx, cur);
        cur += 8u;
        return v;
    };

    for (const char* p = fmt; *p; ++p) {
        if (*p != '%') {
            out.push_back(*p);
            continue;
        }
        const char* spec_start = p++;
        const char* flags_start = p;
        while (*p && strchr("-+ #0", *p)) ++p;
        size_t flags_len = (size_t)(p - flags_start);

        bool has_width = false;
        int width_val = 0;
        if (*p == '*') {
            has_width = true;
            width_val = std::clamp((int)next_u32(), -512, 512);
            ++p;
        } else if (*p >= '0' && *p <= '9') {
            has_width = true;
            while (*p >= '0' && *p <= '9') {
                width_val = std::min(512, width_val * 10 + (*p - '0'));
                ++p;
            }
        }

        bool has_prec = false;
        int prec_val = 0;
        if (*p == '.') {
            has_prec = true;
            ++p;
            if (*p == '*') {
                prec_val = (int)next_u32();
                if (prec_val < 0) { has_prec = false; prec_val = 0; }
                else prec_val = std::min(prec_val, 512);
                ++p;
            } else {
                while (*p >= '0' && *p <= '9') {
                    prec_val = std::min(512, prec_val * 10 + (*p - '0'));
                    ++p;
                }
            }
        }
        int is_ll = 0, is_l = 0;
        if (*p == 'l') {
            is_l = 1; ++p;
            if (*p == 'l') { is_ll = 1; ++p; }
        } else if (*p == 'h') {
            ++p; if (*p == 'h') ++p;
        }
        char conv = *p;
        if (!conv) break;

        if (conv == '%') {
            out.push_back('%');
            continue;
        }

        /* Build normalized subfmt with concrete numeric width/precision (no '*' vararg hazards) */
        char flags_buf[16] = {};
        if (flags_len >= sizeof(flags_buf)) flags_len = sizeof(flags_buf) - 1;
        memcpy(flags_buf, flags_start, flags_len);
        flags_buf[flags_len] = '\0';

        char w_buf[16] = {};
        char pr_buf[16] = {};
        if (has_width) {
            if (width_val < 0) {
                if (!strchr(flags_buf, '-') && strlen(flags_buf) + 1 < sizeof(flags_buf)) {
                    strcat(flags_buf, "-");
                }
                snprintf(w_buf, sizeof(w_buf), "%d", -width_val);
            } else {
                snprintf(w_buf, sizeof(w_buf), "%d", width_val);
            }
        }
        if (has_prec) {
            snprintf(pr_buf, sizeof(pr_buf), ".%d", prec_val);
        }

        char subfmt[64];
        snprintf(subfmt, sizeof(subfmt), "%%%s%s%s%s%c",
                 flags_buf, w_buf, pr_buf, is_ll ? "ll" : "", conv);
        (void)spec_start;

        char buf[1024];
        if (conv == 's') {
            uint32_t s_va = next_u32();
            const char* s = s_va ? reinterpret_cast<const char*>(MEM_PTR(ctx, s_va)) : "(null)";
            snprintf(buf, sizeof(buf), subfmt, s);
            out.append(buf);
        } else if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' || conv == 'g' || conv == 'G') {
            double v = next_f64();
            snprintf(buf, sizeof(buf), subfmt, v);
            out.append(buf);
        } else if (conv == 'd' || conv == 'i') {
            if (is_ll) {
                int64_t v = (int64_t)next_u64();
                snprintf(buf, sizeof(buf), subfmt, v);
            } else {
                int32_t v = (int32_t)next_u32();
                snprintf(buf, sizeof(buf), subfmt, v);
            }
            out.append(buf);
        } else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
            if (is_ll) {
                uint64_t v = next_u64();
                snprintf(buf, sizeof(buf), subfmt, v);
            } else {
                uint32_t v = next_u32();
                snprintf(buf, sizeof(buf), subfmt, v);
            }
            out.append(buf);
        } else if (conv == 'p') {
            uint32_t v = next_u32();
            snprintf(buf, sizeof(buf), "0x%08x", v);
            out.append(buf);
        } else if (conv == 'c') {
            int v = (int)(uint8_t)next_u32();
            snprintf(buf, sizeof(buf), subfmt, v);
            out.append(buf);
        } else {
            (void)is_l;
            out.append(subfmt);
        }
    }

    if (dst && cap > 0) {
        size_t n = out.size() < (cap - 1) ? out.size() : (cap - 1);
        memcpy(dst, out.data(), n);
        dst[n] = '\0';
    }
    return (int)out.size();
}

/* --- GCC 3.3 libstdc++.so.5 std::string (_Rep header = 12 bytes before chars) --- */
struct Gcc33StringRep {
    uint32_t length;
    uint32_t capacity;
    int32_t  refcount;
};

uint32_t gcc33_str_alloc(const char* s, uint32_t len, uint32_t cap) {
    if (cap < len) cap = len;
    if (cap < 16u) cap = 16u;
    uint32_t rep_va = guest_malloc((uint32_t)sizeof(Gcc33StringRep) + cap + 1u);
    if (!rep_va) return 0;
    Gcc33StringRep* rep = reinterpret_cast<Gcc33StringRep*>(g_runtime.arena + rep_va);
    rep->length = len;
    rep->capacity = cap;
    rep->refcount = 0;
    uint32_t data_va = rep_va + (uint32_t)sizeof(Gcc33StringRep);
    if (s && len > 0) memcpy(g_runtime.arena + data_va, s, len);
    g_runtime.arena[data_va + len] = 0;
    return data_va;
}

uint32_t gcc33_str_length(uint32_t data_va) {
    if (!data_va) return 0u;
    if (data_va >= GUEST_HEAP_BASE + sizeof(Gcc33StringRep) &&
        data_va < GUEST_HEAP_BASE + GUEST_HEAP_SIZE) {
        const Gcc33StringRep* rep = reinterpret_cast<const Gcc33StringRep*>(
            g_runtime.arena + data_va - sizeof(Gcc33StringRep));
        if (rep->length <= rep->capacity && data_va + rep->length < GUEST_HEAP_BASE + GUEST_HEAP_SIZE) {
            return rep->length;
        }
    }
    return (uint32_t)strlen(reinterpret_cast<const char*>(g_runtime.arena + data_va));
}

void gcc33_str_release_old(uint32_t data_va) {
    if (data_va >= GUEST_HEAP_BASE + sizeof(Gcc33StringRep) &&
        data_va < GUEST_HEAP_BASE + GUEST_HEAP_SIZE) {
        uint32_t rep_va = data_va - (uint32_t)sizeof(Gcc33StringRep);
        Gcc33StringRep* rep = reinterpret_cast<Gcc33StringRep*>(g_runtime.arena + rep_va);
        if (rep->refcount > 0) {
            rep->refcount--;
        } else {
            guest_free(rep_va);
        }
    }
}

uint32_t g_ctype_table_va = 0;
int      g_posix_diag = 0;
uint32_t g_inet_ntoa_buf_va = 0;
uint32_t get_ctype_table() {
    if (g_ctype_table_va) return g_ctype_table_va;
    /* Allocate 384 uint16_t entries; return pointer to index 128 (EOF..255) */
    uint32_t base = guest_calloc(384u, 2u);
    uint16_t* tbl = reinterpret_cast<uint16_t*>(g_runtime.arena + base) + 128;
    for (int c = 0; c < 256; ++c) {
        uint16_t m = 0;
        if (isupper(c)) m |= 0x0100;
        if (islower(c)) m |= 0x0200;
        if (isalpha(c)) m |= 0x0400;
        if (isdigit(c)) m |= 0x0800;
        if (isxdigit(c)) m |= 0x1000;
        if (isspace(c)) m |= 0x2000;
        if (isprint(c)) m |= 0x4000;
        if (ispunct(c)) m |= 0x0004;
        if (iscntrl(c)) m |= 0x0002;
        tbl[c] = m;
    }
    uint32_t ptr_va = guest_malloc(4u);
    uint32_t table_va = base + 128u * 2u;
    memcpy(g_runtime.arena + ptr_va, &table_va, 4);
    g_ctype_table_va = ptr_va;
    return g_ctype_table_va;
}

} // namespace

void posix_shim_set_diag(int enabled) {
    g_posix_diag = enabled;
}

void recomp_plt_call(RecompContext* ctx, const char* sym) {
    if (!sym) return;

    if (ctx->boot_trace && ctx->call_count <= 200) {
        fprintf(stderr, "  [PLT] %s (esp=0x%08x)\n", sym, ctx->esp);
    }

    if (strcmp(sym, "kswap_collect") == 0) {
        hook_kswap_collect(ctx);
        return;
    }
    if (recomp_try_gl_plt(ctx, sym)) return;
    if (recomp_try_sega_audio_plt(ctx, sym)) return;

    /* --- C Runtime Startup --- */
    if (strcmp(sym, "__libc_start_main") == 0) {
        uint32_t main_va = arg_u32(ctx, 0);
        uint32_t argc = arg_u32(ctx, 1);
        uint32_t argv = arg_u32(ctx, 2);
        uint32_t init_va = arg_u32(ctx, 3);
        ctx->esp += 4u;
        if (init_va) recomp_invoke_va(ctx, init_va);
        RECOMP_PUSH32(ctx, 0u);    /* envp */
        RECOMP_PUSH32(ctx, argv);
        RECOMP_PUSH32(ctx, argc);
        recomp_invoke_va(ctx, main_va);
        ctx->esp += 12u;
        return;
    }
    if (strcmp(sym, "__gmon_start__") == 0 || strcmp(sym, "_Jv_RegisterClasses") == 0 ||
        strcmp(sym, "__cxa_atexit") == 0) {
        ctx->eax = 0;
        ctx->esp += 4u;
        return;
    }

    /* --- Memory & Heap --- */
    if (strcmp(sym, "malloc") == 0 || strcmp(sym, "_Znwj") == 0 || strcmp(sym, "_Znaj") == 0 ||
        strcmp(sym, "_ZNSt24__default_alloc_templateILb1ELi0EE8allocateEj") == 0) {
        ctx->eax = guest_malloc(arg_u32(ctx, 0));
    } else if (strcmp(sym, "calloc") == 0) {
        ctx->eax = guest_calloc(arg_u32(ctx, 0), arg_u32(ctx, 1));
    } else if (strcmp(sym, "realloc") == 0) {
        ctx->eax = guest_realloc(arg_u32(ctx, 0), arg_u32(ctx, 1));
    } else if (strcmp(sym, "free") == 0 || strcmp(sym, "_ZdlPv") == 0 ||
               strcmp(sym, "_ZNSt24__default_alloc_templateILb1ELi0EE10deallocateEPvj") == 0) {
        guest_free(arg_u32(ctx, 0));
    } else if (strcmp(sym, "memcpy") == 0) {
        uint32_t d = arg_u32(ctx, 0);
        memcpy(MEM_PTR(ctx, d), arg_ptr(ctx, 1), arg_u32(ctx, 2));
        ctx->eax = d;
    } else if (strcmp(sym, "memmove") == 0) {
        uint32_t d = arg_u32(ctx, 0);
        memmove(MEM_PTR(ctx, d), arg_ptr(ctx, 1), arg_u32(ctx, 2));
        ctx->eax = d;
    } else if (strcmp(sym, "memset") == 0) {
        uint32_t d = arg_u32(ctx, 0);
        memset(MEM_PTR(ctx, d), arg_i32(ctx, 1), arg_u32(ctx, 2));
        ctx->eax = d;
    }
    /* --- Strings & Formatting --- */
    else if (strcmp(sym, "strcpy") == 0) {
        uint32_t d = arg_u32(ctx, 0);
        strcpy((char*)MEM_PTR(ctx, d), arg_cstr(ctx, 1));
        ctx->eax = d;
    } else if (strcmp(sym, "strncpy") == 0) {
        uint32_t d = arg_u32(ctx, 0);
        strncpy((char*)MEM_PTR(ctx, d), arg_cstr(ctx, 1), arg_u32(ctx, 2));
        ctx->eax = d;
    } else if (strcmp(sym, "strcat") == 0) {
        uint32_t d = arg_u32(ctx, 0);
        strcat((char*)MEM_PTR(ctx, d), arg_cstr(ctx, 1));
        ctx->eax = d;
    } else if (strcmp(sym, "strncat") == 0) {
        uint32_t d = arg_u32(ctx, 0);
        strncat((char*)MEM_PTR(ctx, d), arg_cstr(ctx, 1), arg_u32(ctx, 2));
        ctx->eax = d;
    } else if (strcmp(sym, "strcmp") == 0) {
        ctx->eax = (uint32_t)strcmp(arg_cstr(ctx, 0), arg_cstr(ctx, 1));
    } else if (strcmp(sym, "strncmp") == 0) {
        ctx->eax = (uint32_t)strncmp(arg_cstr(ctx, 0), arg_cstr(ctx, 1), arg_u32(ctx, 2));
    } else if (strcmp(sym, "strstr") == 0) {
        const char* hay = arg_cstr(ctx, 0);
        const char* hit = strstr(hay, arg_cstr(ctx, 1));
        ctx->eax = hit ? (arg_u32(ctx, 0) + (uint32_t)(hit - hay)) : 0u;
    } else if (strcmp(sym, "index") == 0) {
        const char* s = arg_cstr(ctx, 0);
        const char* hit = strchr(s, arg_i32(ctx, 1));
        ctx->eax = hit ? (arg_u32(ctx, 0) + (uint32_t)(hit - s)) : 0u;
    } else if (strcmp(sym, "tolower") == 0) {
        ctx->eax = (uint32_t)tolower(arg_i32(ctx, 0));
    } else if (strcmp(sym, "__ctype_b_loc") == 0) {
        ctx->eax = get_ctype_table();
    } else if (strcmp(sym, "__strtol_internal") == 0) {
        const char* s = arg_cstr(ctx, 0);
        uint32_t end_va = arg_u32(ctx, 1);
        int base = arg_i32(ctx, 2);
        char* endp = nullptr;
        long r = strtol(s, &endp, base);
        if (end_va && endp) MEM_W32(ctx, end_va, arg_u32(ctx, 0) + (uint32_t)(endp - s));
        ctx->eax = (uint32_t)(int32_t)r;
    } else if (strcmp(sym, "__strtoul_internal") == 0) {
        const char* s = arg_cstr(ctx, 0);
        uint32_t end_va = arg_u32(ctx, 1);
        int base = arg_i32(ctx, 2);
        char* endp = nullptr;
        unsigned long r = strtoul(s, &endp, base);
        if (end_va && endp) MEM_W32(ctx, end_va, arg_u32(ctx, 0) + (uint32_t)(endp - s));
        ctx->eax = (uint32_t)r;
    } else if (strcmp(sym, "strerror") == 0) {
        ctx->eax = guest_alloc_cstr(strerror(arg_i32(ctx, 0)));
    } else if (strcmp(sym, "puts") == 0) {
        ctx->eax = (uint32_t)puts(arg_cstr(ctx, 0));
    } else if (strcmp(sym, "printf") == 0) {
        char tmp[4096];
        int n = guest_vsnprintf(ctx, tmp, sizeof(tmp), arg_cstr(ctx, 0), ctx->esp + 8u);
        fwrite(tmp, 1, strlen(tmp), stdout);
        ctx->eax = (uint32_t)n;
    } else if (strcmp(sym, "fprintf") == 0) {
        FILE* f = resolve_guest_file(arg_u32(ctx, 0));
        char tmp[4096];
        int n = guest_vsnprintf(ctx, tmp, sizeof(tmp), arg_cstr(ctx, 1), ctx->esp + 12u);
        if (f) fwrite(tmp, 1, strlen(tmp), f);
        ctx->eax = (uint32_t)n;
    } else if (strcmp(sym, "sprintf") == 0) {
        char* dst = (char*)arg_ptr(ctx, 0);
        int n = guest_vsnprintf(ctx, dst, 65536, arg_cstr(ctx, 1), ctx->esp + 12u);
        ctx->eax = (uint32_t)n;
    } else if (strcmp(sym, "snprintf") == 0) {
        char* dst = (char*)arg_ptr(ctx, 0);
        uint32_t cap = arg_u32(ctx, 1);
        int n = guest_vsnprintf(ctx, dst, cap, arg_cstr(ctx, 2), ctx->esp + 16u);
        ctx->eax = (uint32_t)n;
    } else if (strcmp(sym, "vsprintf") == 0) {
        char* dst = (char*)arg_ptr(ctx, 0);
        int n = guest_vsnprintf(ctx, dst, 65536, arg_cstr(ctx, 1), arg_u32(ctx, 2));
        ctx->eax = (uint32_t)n;
    } else if (strcmp(sym, "vsnprintf") == 0) {
        char* dst = (char*)arg_ptr(ctx, 0);
        uint32_t cap = arg_u32(ctx, 1);
        int n = guest_vsnprintf(ctx, dst, cap, arg_cstr(ctx, 2), arg_u32(ctx, 3));
        ctx->eax = (uint32_t)n;
    } else if (strcmp(sym, "sscanf") == 0) {
        const char* str = arg_cstr(ctx, 0);
        const char* fmt = arg_cstr(ctx, 1);
        if (!str || !fmt) {
            ctx->eax = 0;
        } else {
            void* a[8] = {};
            int n = 0;
            for (const char* p = fmt; *p && n < 8; ++p) {
                if (*p == '%') {
                    ++p;
                    if (*p == '%' || *p == '\0') continue;
                    if (*p == '*') {
                        while (*p && !isalpha((unsigned char)*p) && *p != '[' && *p != '%') ++p;
                        if (*p == '[') {
                            ++p;
                            if (*p == '^') ++p;
                            if (*p == ']') ++p;
                            while (*p && *p != ']') ++p;
                        }
                        continue;
                    }
                    while (*p && !isalpha((unsigned char)*p) && *p != '[' && *p != '%') ++p;
                    if (*p == '[') {
                        ++p;
                        if (*p == '^') ++p;
                        if (*p == ']') ++p;
                        while (*p && *p != ']') ++p;
                    }
                    a[n] = arg_ptr(ctx, 2 + n);
                    n++;
                }
            }
            int r = 0;
            switch (n) {
            case 0: r = sscanf(str, fmt); break;
            case 1: r = sscanf(str, fmt, a[0]); break;
            case 2: r = sscanf(str, fmt, a[0], a[1]); break;
            case 3: r = sscanf(str, fmt, a[0], a[1], a[2]); break;
            case 4: r = sscanf(str, fmt, a[0], a[1], a[2], a[3]); break;
            case 5: r = sscanf(str, fmt, a[0], a[1], a[2], a[3], a[4]); break;
            case 6: r = sscanf(str, fmt, a[0], a[1], a[2], a[3], a[4], a[5]); break;
            case 7: r = sscanf(str, fmt, a[0], a[1], a[2], a[3], a[4], a[5], a[6]); break;
            default: r = sscanf(str, fmt, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]); break;
            }
            ctx->eax = (uint32_t)r;
        }
    } else if (strcmp(sym, "perror") == 0) {
        perror(arg_cstr(ctx, 0));
    }
    /* --- File I/O --- */
    else if (strcmp(sym, "fopen") == 0) {
        const char* gp = arg_cstr(ctx, 0);
        char win_path[1024];
        guest_resolve_path(gp, win_path, sizeof(win_path));
        const char* mode = arg_cstr(ctx, 1);
        if (mode && (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+'))) {
            ensure_parent_dirs(win_path);
        }
        FILE* f = fopen(win_path, mode ? mode : "rb");
        if (!f && g_posix_diag) {
            fprintf(stderr, "[IO FAIL] fopen guest='%s' win='%s' mode='%s'\n",
                    gp ? gp : "(null)", win_path, mode ? mode : "rb");
        }
        ctx->eax = register_guest_file(f);
    } else if (strcmp(sym, "fclose") == 0) {
        uint32_t f_va = arg_u32(ctx, 0);
        FILE* f = resolve_guest_file(f_va);
        int r = (f && f != stdin && f != stdout && f != stderr) ? fclose(f) : 0;
        {
            std::lock_guard<std::mutex> lock(g_io_mutex);
            g_files.erase(f_va);
        }
        ctx->eax = (uint32_t)r;
    } else if (strcmp(sym, "fread") == 0) {
        FILE* f = resolve_guest_file(arg_u32(ctx, 3));
        ctx->eax = f ? (uint32_t)fread(arg_ptr(ctx, 0), arg_u32(ctx, 1), arg_u32(ctx, 2), f) : 0u;
    } else if (strcmp(sym, "fwrite") == 0) {
        FILE* f = resolve_guest_file(arg_u32(ctx, 3));
        ctx->eax = f ? (uint32_t)fwrite(arg_ptr(ctx, 0), arg_u32(ctx, 1), arg_u32(ctx, 2), f) : 0u;
    } else if (strcmp(sym, "fseek") == 0) {
        FILE* f = resolve_guest_file(arg_u32(ctx, 0));
        ctx->eax = f ? (uint32_t)fseek(f, arg_i32(ctx, 1), arg_i32(ctx, 2)) : (uint32_t)-1;
    } else if (strcmp(sym, "ftell") == 0) {
        FILE* f = resolve_guest_file(arg_u32(ctx, 0));
        ctx->eax = f ? (uint32_t)ftell(f) : (uint32_t)-1;
    } else if (strcmp(sym, "rewind") == 0) {
        FILE* f = resolve_guest_file(arg_u32(ctx, 0));
        if (f) rewind(f);
    } else if (strcmp(sym, "feof") == 0) {
        FILE* f = resolve_guest_file(arg_u32(ctx, 0));
        ctx->eax = f ? (uint32_t)feof(f) : 1u;
    } else if (strcmp(sym, "ferror") == 0) {
        FILE* f = resolve_guest_file(arg_u32(ctx, 0));
        ctx->eax = f ? (uint32_t)ferror(f) : 1u;
    } else if (strcmp(sym, "fgets") == 0) {
        FILE* f = resolve_guest_file(arg_u32(ctx, 2));
        uint32_t buf_va = arg_u32(ctx, 0);
        char* r = f ? fgets((char*)MEM_PTR(ctx, buf_va), arg_i32(ctx, 1), f) : nullptr;
        ctx->eax = r ? buf_va : 0u;
    } else if (strcmp(sym, "fputc") == 0) {
        FILE* f = resolve_guest_file(arg_u32(ctx, 1));
        ctx->eax = f ? (uint32_t)fputc(arg_i32(ctx, 0), f) : (uint32_t)-1;
    } else if (strcmp(sym, "fflush") == 0) {
        uint32_t f_va = arg_u32(ctx, 0);
        FILE* f = f_va ? resolve_guest_file(f_va) : nullptr;
        ctx->eax = f_va ? (f ? (uint32_t)fflush(f) : (uint32_t)-1) : (uint32_t)fflush(nullptr);
    } else if (strcmp(sym, "open") == 0) {
        const char* gp = arg_cstr(ctx, 0);
        char win_path[1024];
        guest_resolve_path(gp, win_path, sizeof(win_path));
        int flags = arg_i32(ctx, 1);
        int wflags = _O_BINARY;
        if ((flags & 3) == 1) wflags |= _O_WRONLY;
        else if ((flags & 3) == 2) wflags |= _O_RDWR;
        else wflags |= _O_RDONLY;
        if (flags & 0100) {
            wflags |= _O_CREAT;
            ensure_parent_dirs(win_path);
        }
        if (flags & 01000) wflags |= _O_TRUNC;
        int fd = _open(win_path, wflags, _S_IREAD | _S_IWRITE);
        if (fd < 0 && g_posix_diag) {
            fprintf(stderr, "[IO FAIL] open guest='%s' win='%s' flags=0x%x\n",
                    gp ? gp : "(null)", win_path, (unsigned)flags);
        }
        ctx->eax = (uint32_t)fd;
    } else if (strcmp(sym, "close") == 0) {
        ctx->eax = (uint32_t)_close(arg_i32(ctx, 0));
    } else if (strcmp(sym, "read") == 0) {
        ctx->eax = (uint32_t)_read(arg_i32(ctx, 0), arg_ptr(ctx, 1), arg_u32(ctx, 2));
    } else if (strcmp(sym, "write") == 0) {
        ctx->eax = (uint32_t)_write(arg_i32(ctx, 0), arg_ptr(ctx, 1), arg_u32(ctx, 2));
    } else if (strcmp(sym, "lseek") == 0) {
        ctx->eax = (uint32_t)_lseek(arg_i32(ctx, 0), arg_i32(ctx, 1), arg_i32(ctx, 2));
    } else if (strcmp(sym, "fsync") == 0) {
        ctx->eax = (uint32_t)_commit(arg_i32(ctx, 0));
    } else if (strcmp(sym, "mkdir") == 0) {
        char win_path[1024];
        guest_resolve_path(arg_cstr(ctx, 0), win_path, sizeof(win_path));
        ctx->eax = (uint32_t)_mkdir(win_path);
    } else if (strcmp(sym, "chdir") == 0) {
        ctx->eax = (uint32_t)guest_chdir(arg_cstr(ctx, 0));
    } else if (strcmp(sym, "remove") == 0 || strcmp(sym, "unlink") == 0) {
        char win_path[1024];
        guest_resolve_path(arg_cstr(ctx, 0), win_path, sizeof(win_path));
        ctx->eax = (uint32_t)remove(win_path);
    } else if (strcmp(sym, "__xstat") == 0) {
        char win_path[1024];
        guest_resolve_path(arg_cstr(ctx, 1), win_path, sizeof(win_path));
        struct _stat32 st;
        int r = _stat32(win_path, &st);
        uint32_t st_va = arg_u32(ctx, 2);
        if (r == 0 && st_va) {
            memset(MEM_PTR(ctx, st_va), 0, 88);
            MEM_W32(ctx, st_va + 16u, (uint32_t)st.st_mode);
            MEM_W32(ctx, st_va + 44u, (uint32_t)st.st_size);
        }
        ctx->eax = (uint32_t)r;
    } else if (strcmp(sym, "opendir") == 0) {
        const char* gp = arg_cstr(ctx, 0);
        char win_path[1024], pat[1040];
        guest_resolve_path(gp, win_path, sizeof(win_path));
        if (gp && (strncmp(gp, "/home/disk1", 11) == 0 || strncmp(gp, "/disk1", 6) == 0)) {
            ensure_dir_tree(win_path);
        }
        snprintf(pat, sizeof(pat), "%s\\*", win_path);
        GuestDir* gd = new GuestDir();
        gd->find_handle = FindFirstFileA(pat, &gd->fdata);
        if (gd->find_handle == INVALID_HANDLE_VALUE) {
            delete gd;
            ctx->eax = 0;
        } else {
            gd->dirent_va = guest_calloc(1, 280);
            std::lock_guard<std::mutex> lock(g_io_mutex);
            uint32_t va = g_next_dir_va;
            g_next_dir_va += 4u;
            g_dirs[va] = gd;
            ctx->eax = va;
        }
    } else if (strcmp(sym, "readdir") == 0) {
        GuestDir* gd = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_io_mutex);
            auto it = g_dirs.find(arg_u32(ctx, 0));
            if (it != g_dirs.end()) gd = it->second;
        }
        if (!gd) {
            ctx->eax = 0;
        } else {
            BOOL ok = gd->first ? TRUE : FindNextFileA(gd->find_handle, &gd->fdata);
            gd->first = false;
            if (!ok) {
                ctx->eax = 0;
            } else {
                MEM_W32(ctx, gd->dirent_va + 0u, 1u);
                MEM_W16(ctx, gd->dirent_va + 8u, 268u);
                MEM_W8(ctx, gd->dirent_va + 10u, (gd->fdata.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 4u : 8u);
                strncpy((char*)MEM_PTR(ctx, gd->dirent_va + 11u), gd->fdata.cFileName, 255);
                ctx->eax = gd->dirent_va;
            }
        }
    } else if (strcmp(sym, "closedir") == 0) {
        uint32_t va = arg_u32(ctx, 0);
        GuestDir* gd = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_io_mutex);
            auto it = g_dirs.find(va);
            if (it != g_dirs.end()) {
                gd = it->second;
                g_dirs.erase(it);
            }
        }
        if (gd) {
            if (gd->find_handle != INVALID_HANDLE_VALUE) FindClose(gd->find_handle);
            guest_free(gd->dirent_va);
            delete gd;
        }
        ctx->eax = 0;
    }
    /* --- Time, Sleep, Process, Algo --- */
    else if (strcmp(sym, "gettimeofday") == 0) {
        uint32_t tv_va = arg_u32(ctx, 0);
        if (tv_va) {
            struct MonotonicClockBase {
                LARGE_INTEGER freq = {};
                LARGE_INTEGER start_qpc = {};
                uint64_t base_usec = 0;
                MonotonicClockBase() {
                    timeBeginPeriod(1);
                    QueryPerformanceFrequency(&freq);
                    QueryPerformanceCounter(&start_qpc);
                    FILETIME ft = {};
                    GetSystemTimeAsFileTime(&ft);
                    uint64_t t = (((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) - 116444736000000000ULL;
                    base_usec = t / 10ULL;
                }
            };
            static const MonotonicClockBase s_clk;
            LARGE_INTEGER now = {};
            QueryPerformanceCounter(&now);
            uint64_t delta = (now.QuadPart > s_clk.start_qpc.QuadPart)
                                 ? (uint64_t)(now.QuadPart - s_clk.start_qpc.QuadPart)
                                 : 0ULL;
            uint64_t fq = (s_clk.freq.QuadPart > 0) ? (uint64_t)s_clk.freq.QuadPart : 1000000ULL;
            uint64_t elapsed_us = (delta / fq) * 1000000ULL + ((delta % fq) * 1000000ULL) / fq;
            uint64_t total_us = s_clk.base_usec + elapsed_us;
            MEM_W32(ctx, tv_va + 0u, (uint32_t)(total_us / 1000000ULL));
            MEM_W32(ctx, tv_va + 4u, (uint32_t)(total_us % 1000000ULL));
        }
        ctx->eax = 0;
    } else if (strcmp(sym, "time") == 0) {
        uint32_t t = (uint32_t)time(nullptr);
        uint32_t p = arg_u32(ctx, 0);
        if (p) MEM_W32(ctx, p, t);
        ctx->eax = t;
    } else if (strcmp(sym, "localtime_r") == 0) {
        uint32_t t_va = arg_u32(ctx, 0);
        uint32_t out_va = arg_u32(ctx, 1);
        if (t_va && out_va) {
            time_t t = (time_t)MEM_R32(ctx, t_va);
            struct tm lt_buf = {};
            if (localtime_s(&lt_buf, &t) == 0) {
                int32_t* gtm = (int32_t*)MEM_PTR(ctx, out_va);
                gtm[0] = lt_buf.tm_sec;  gtm[1] = lt_buf.tm_min;  gtm[2] = lt_buf.tm_hour;
                gtm[3] = lt_buf.tm_mday; gtm[4] = lt_buf.tm_mon;  gtm[5] = lt_buf.tm_year;
                gtm[6] = lt_buf.tm_wday; gtm[7] = lt_buf.tm_yday; gtm[8] = lt_buf.tm_isdst;
            }
        }
        ctx->eax = out_va;
    } else if (strcmp(sym, "usleep") == 0) {
        static bool s_timer_init = false;
        if (!s_timer_init) { timeBeginPeriod(1); s_timer_init = true; }
        uint32_t us = arg_u32(ctx, 0);
        if (us >= 1000u) Sleep(us / 1000u);
        else if (us > 0u) SwitchToThread();
        ctx->eax = 0;
    } else if (strcmp(sym, "sleep") == 0) {
        Sleep(arg_u32(ctx, 0) * 1000u);
        ctx->eax = 0;
    } else if (strcmp(sym, "srand") == 0) {
        srand(arg_u32(ctx, 0));
    } else if (strcmp(sym, "rand") == 0) {
        ctx->eax = (uint32_t)rand();
    } else if (strcmp(sym, "qsort") == 0) {
        uint32_t base_va = arg_u32(ctx, 0);
        uint32_t nmemb = arg_u32(ctx, 1);
        uint32_t sz = arg_u32(ctx, 2);
        uint32_t cmp_va = arg_u32(ctx, 3);
        const RecompDispatchEntry* cmp_e = recomp_lookup_entry(cmp_va);
        if (cmp_e && sz > 0 && nmemb > 1) {
            uint32_t tmp_va = guest_malloc(sz);
            if (tmp_va) {
                /* O(N log N) Ciura Shellsort using guest comparator callback */
                static const uint32_t kGaps[] = { 1750u, 701u, 301u, 132u, 57u, 23u, 10u, 4u, 1u };
                for (uint32_t gap : kGaps) {
                    if (gap >= nmemb) continue;
                    for (uint32_t i = gap; i < nmemb; ++i) {
                        memcpy(MEM_PTR(ctx, tmp_va), MEM_PTR(ctx, base_va + i * sz), sz);
                        uint32_t j = i;
                        while (j >= gap) {
                            uint32_t prev_va = base_va + (j - gap) * sz;
                            RECOMP_PUSH32(ctx, tmp_va);
                            RECOMP_PUSH32(ctx, prev_va);
                            recomp_invoke_va(ctx, cmp_va);
                            ctx->esp += 8u;
                            if ((int32_t)ctx->eax <= 0) break;
                            memcpy(MEM_PTR(ctx, base_va + j * sz), MEM_PTR(ctx, prev_va), sz);
                            j -= gap;
                        }
                        if (j != i) {
                            memcpy(MEM_PTR(ctx, base_va + j * sz), MEM_PTR(ctx, tmp_va), sz);
                        }
                    }
                }
                guest_free(tmp_va);
            }
        }
    } else if (strcmp(sym, "exit") == 0) {
        ctx->stop_requested = 1;
        ctx->eax = arg_u32(ctx, 0);
    } else if (strcmp(sym, "inet_ntoa") == 0) {
        if (!g_inet_ntoa_buf_va) {
            g_inet_ntoa_buf_va = guest_malloc(32u);
        }
        uint32_t addr = arg_u32(ctx, 0);
        char ipbuf[32];
        snprintf(ipbuf, sizeof(ipbuf), "%u.%u.%u.%u",
                 addr & 0xFFu, (addr >> 8) & 0xFFu, (addr >> 16) & 0xFFu, (addr >> 24) & 0xFFu);
        if (g_inet_ntoa_buf_va) {
            memcpy(g_runtime.arena + g_inet_ntoa_buf_va, ipbuf, strlen(ipbuf) + 1);
        }
        ctx->eax = g_inet_ntoa_buf_va;
    }
    /* --- POSIX Stubs (serial, syslog, fork, signals, sockets) --- */
    else if (strcmp(sym, "openlog") == 0 || strcmp(sym, "closelog") == 0 || strcmp(sym, "syslog") == 0 ||
             strcmp(sym, "sync") == 0 || strcmp(sym, "sigaction") == 0 || strcmp(sym, "sigfillset") == 0 ||
             strcmp(sym, "alarm") == 0 || strcmp(sym, "iopl") == 0 || strcmp(sym, "cfmakeraw") == 0 ||
             strcmp(sym, "cfsetispeed") == 0 || strcmp(sym, "cfsetospeed") == 0 ||
             strcmp(sym, "tcflush") == 0 || strcmp(sym, "tcgetattr") == 0 || strcmp(sym, "tcsetattr") == 0 ||
             strcmp(sym, "fcntl") == 0 || strcmp(sym, "ioctl") == 0 ||
             strcmp(sym, "socket") == 0 || strcmp(sym, "bind") == 0 || strcmp(sym, "setsockopt") == 0 ||
             strcmp(sym, "sendto") == 0 || strcmp(sym, "recvfrom") == 0 || strcmp(sym, "select") == 0 ||
             strcmp(sym, "inet_addr") == 0 || strcmp(sym, "inet_aton") == 0 ||
             strcmp(sym, "popen") == 0 || strcmp(sym, "pclose") == 0 || strcmp(sym, "system") == 0 ||
             strcmp(sym, "fork") == 0 || strcmp(sym, "execlp") == 0 || strcmp(sym, "kill") == 0) {
        ctx->eax = 0;
    }
    /* --- pthreads / semaphores --- */
    else if (strcmp(sym, "pthread_mutex_init") == 0) {
        uint32_t m_va = arg_u32(ctx, 0);
        if (m_va) {
            std::lock_guard<std::mutex> lk(g_sync_mutex);
            uint32_t id = g_next_sync_id++;
            g_mutexes[id] = new GuestMutex();
            MEM_W32(ctx, m_va, id);
        }
        ctx->eax = 0;
    } else if (strcmp(sym, "pthread_mutex_destroy") == 0) {
        uint32_t m_va = arg_u32(ctx, 0);
        if (m_va) {
            std::lock_guard<std::mutex> lk(g_sync_mutex);
            uint32_t id = MEM_R32(ctx, m_va);
            auto it = g_mutexes.find(id);
            if (it != g_mutexes.end()) { delete it->second; g_mutexes.erase(it); }
            MEM_W32(ctx, m_va, 0u);
        }
        ctx->eax = 0;
    } else if (strcmp(sym, "pthread_mutex_lock") == 0) {
        GuestMutex* gm = get_or_init_mutex(ctx, arg_u32(ctx, 0));
        if (gm) gm->mtx.lock();
        ctx->eax = 0;
    } else if (strcmp(sym, "pthread_mutex_unlock") == 0) {
        GuestMutex* gm = get_or_init_mutex(ctx, arg_u32(ctx, 0));
        if (gm) gm->mtx.unlock();
        ctx->eax = 0;
    } else if (strcmp(sym, "pthread_cond_init") == 0) {
        uint32_t c_va = arg_u32(ctx, 0);
        if (c_va) {
            std::lock_guard<std::mutex> lk(g_sync_mutex);
            uint32_t id = g_next_sync_id++;
            g_conds[id] = new GuestCond();
            MEM_W32(ctx, c_va, id);
        }
        ctx->eax = 0;
    } else if (strcmp(sym, "pthread_cond_destroy") == 0) {
        uint32_t c_va = arg_u32(ctx, 0);
        if (c_va) {
            std::lock_guard<std::mutex> lk(g_sync_mutex);
            uint32_t id = MEM_R32(ctx, c_va);
            auto it = g_conds.find(id);
            if (it != g_conds.end()) { delete it->second; g_conds.erase(it); }
            MEM_W32(ctx, c_va, 0u);
        }
        ctx->eax = 0;
    } else if (strcmp(sym, "pthread_cond_wait") == 0) {
        GuestCond* gc = get_or_init_cond(ctx, arg_u32(ctx, 0));
        GuestMutex* gm = get_or_init_mutex(ctx, arg_u32(ctx, 1));
        if (gc && gm) {
            gc->cv.wait(gm->mtx);
        }
        ctx->eax = 0;
    } else if (strcmp(sym, "pthread_cond_signal") == 0) {
        GuestCond* gc = get_or_init_cond(ctx, arg_u32(ctx, 0));
        if (gc) gc->cv.notify_one();
        ctx->eax = 0;
    } else if (strcmp(sym, "pthread_cond_broadcast") == 0) {
        GuestCond* gc = get_or_init_cond(ctx, arg_u32(ctx, 0));
        if (gc) gc->cv.notify_all();
        ctx->eax = 0;
    } else if (strcmp(sym, "sem_init") == 0) {
        uint32_t s_va = arg_u32(ctx, 0);
        uint32_t val = arg_u32(ctx, 2);
        GuestSem* s = new GuestSem();
        s->handle = CreateSemaphoreA(nullptr, (LONG)val, 0x7FFFFFFF, nullptr);
        uint32_t id = 0;
        {
            std::lock_guard<std::mutex> lk(g_sync_mutex);
            id = g_next_sync_id++;
            g_sems[id] = s;
        }
        if (s_va) MEM_W32(ctx, s_va, id);
        ctx->eax = 0;
    } else if (strcmp(sym, "sem_wait") == 0) {
        HANDLE h = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_sync_mutex);
            auto it = g_sems.find(MEM_R32(ctx, arg_u32(ctx, 0)));
            if (it != g_sems.end()) h = it->second->handle;
        }
        if (h) WaitForSingleObject(h, INFINITE);
        ctx->eax = 0;
    } else if (strcmp(sym, "sem_post") == 0) {
        HANDLE h = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_sync_mutex);
            auto it = g_sems.find(MEM_R32(ctx, arg_u32(ctx, 0)));
            if (it != g_sems.end()) h = it->second->handle;
        }
        if (h) ReleaseSemaphore(h, 1, nullptr);
        ctx->eax = 0;
    } else if (strcmp(sym, "sem_destroy") == 0) {
        uint32_t id = MEM_R32(ctx, arg_u32(ctx, 0));
        GuestSem* s = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_sync_mutex);
            auto it = g_sems.find(id);
            if (it != g_sems.end()) { s = it->second; g_sems.erase(it); }
        }
        if (s) { CloseHandle(s->handle); delete s; }
        ctx->eax = 0;
    } else if (strcmp(sym, "pthread_create") == 0) {
        uint32_t tid_va = arg_u32(ctx, 0);
        uint32_t fn_va = arg_u32(ctx, 2);
        uint32_t fn_arg = arg_u32(ctx, 3);
        uint32_t stack_va = guest_malloc(0x00100000u);
        if (!stack_va) {
            ctx->eax = 11u; /* EAGAIN */
        } else {
            uint32_t slot = g_next_thread_slot.fetch_add(1);
            GuestThread* gt = new GuestThread();
            {
                std::lock_guard<std::mutex> lk(g_sync_mutex);
                g_threads[slot] = gt;
            }
            if (tid_va) MEM_W32(ctx, tid_va, slot);
            gt->th = std::thread([fn_va, fn_arg, stack_va, slot, gt]() {
                tl_guest_tid = slot;
                RecompContext tctx;
                guest_context_init(&tctx);
                tctx.esp = stack_va + 0x000FF000u;
                tctx.ebp = tctx.esp;
                RECOMP_PUSH32(&tctx, fn_arg);
                run_guest_thread_seh(&tctx, fn_va);
                gt->ret_val = tctx.eax;
            });
            ctx->eax = 0;
        }
    } else if (strcmp(sym, "pthread_join") == 0) {
        uint32_t slot = arg_u32(ctx, 0);
        uint32_t ret_va = arg_u32(ctx, 1);
        GuestThread* gt = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_sync_mutex);
            auto it = g_threads.find(slot);
            if (it != g_threads.end()) gt = it->second;
        }
        if (gt) {
            if (gt->th.joinable()) gt->th.join();
            if (ret_va) MEM_W32(ctx, ret_va, gt->ret_val);
        }
        ctx->eax = 0;
    } else if (strcmp(sym, "pthread_detach") == 0) {
        GuestThread* gt = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_sync_mutex);
            auto it = g_threads.find(arg_u32(ctx, 0));
            if (it != g_threads.end()) gt = it->second;
        }
        if (gt && gt->th.joinable()) gt->th.detach();
        ctx->eax = 0;
    } else if (strcmp(sym, "pthread_self") == 0) {
        ctx->eax = tl_guest_tid;
    } else if (strcmp(sym, "pthread_attr_init") == 0 || strcmp(sym, "pthread_attr_setschedparam") == 0 ||
               strcmp(sym, "pthread_attr_setschedpolicy") == 0 || strcmp(sym, "pthread_getschedparam") == 0 ||
               strcmp(sym, "pthread_setschedparam") == 0) {
        ctx->eax = 0;
    }
    /* --- libm (returns in x87 ST(0)) --- */
    else if (strcmp(sym, "sin") == 0)   fpu_push(ctx, sin(arg_f64_at(ctx, 0)));
    else if (strcmp(sym, "cos") == 0)   fpu_push(ctx, cos(arg_f64_at(ctx, 0)));
    else if (strcmp(sym, "tan") == 0)   fpu_push(ctx, tan(arg_f64_at(ctx, 0)));
    else if (strcmp(sym, "asin") == 0)  fpu_push(ctx, asin(arg_f64_at(ctx, 0)));
    else if (strcmp(sym, "acos") == 0)  fpu_push(ctx, acos(arg_f64_at(ctx, 0)));
    else if (strcmp(sym, "exp") == 0)   fpu_push(ctx, exp(arg_f64_at(ctx, 0)));
    else if (strcmp(sym, "log") == 0)   fpu_push(ctx, log(arg_f64_at(ctx, 0)));
    else if (strcmp(sym, "log10") == 0) fpu_push(ctx, log10(arg_f64_at(ctx, 0)));
    else if (strcmp(sym, "pow") == 0)   fpu_push(ctx, pow(arg_f64_at(ctx, 0), arg_f64_at(ctx, 8)));
    else if (strcmp(sym, "sinf") == 0)  fpu_push(ctx, (double)sinf(arg_f32(ctx, 0)));
    else if (strcmp(sym, "cosf") == 0)  fpu_push(ctx, (double)cosf(arg_f32(ctx, 0)));
    else if (strcmp(sym, "tanf") == 0)  fpu_push(ctx, (double)tanf(arg_f32(ctx, 0)));
    else if (strcmp(sym, "logf") == 0)  fpu_push(ctx, (double)logf(arg_f32(ctx, 0)));
    else if (strcmp(sym, "log10f") == 0) fpu_push(ctx, (double)log10f(arg_f32(ctx, 0)));
    else if (strcmp(sym, "powf") == 0)  fpu_push(ctx, (double)powf(arg_f32(ctx, 0), arg_f32(ctx, 1)));
    else if (strcmp(sym, "__isnanf") == 0) ctx->eax = (uint32_t)isnan(arg_f32(ctx, 0));
    else if (strcmp(sym, "__divdi3") == 0) {
        int64_t a = (int64_t)MEM_R64(ctx, ctx->esp + 4u);
        int64_t b = (int64_t)MEM_R64(ctx, ctx->esp + 12u);
        int64_t q = (b != 0) ? (a / b) : 0;
        ctx->eax = (uint32_t)q;
        ctx->edx = (uint32_t)((uint64_t)q >> 32);
    } else if (strcmp(sym, "__fixunsdfdi") == 0) {
        uint64_t v = (uint64_t)arg_f64_at(ctx, 0);
        ctx->eax = (uint32_t)v;
        ctx->edx = (uint32_t)(v >> 32);
    }
    /* --- GCC 3.3 libstdc++.so.5 std::string & C++ runtime --- */
    else if (strcmp(sym, "_ZNSt8ios_base4InitC1Ev") == 0 || strcmp(sym, "_ZNSt8ios_base4InitD1Ev") == 0 ||
             strcmp(sym, "_Unwind_Resume") == 0 || strcmp(sym, "__cxa_begin_catch") == 0 ||
             strcmp(sym, "__cxa_end_catch") == 0 || strcmp(sym, "__cxa_rethrow") == 0 ||
             strcmp(sym, "__gxx_personality_v0") == 0) {
        ctx->eax = 0;
    } else if (strcmp(sym, "_ZNSsC1EPKcRKSaIcE") == 0) {
        uint32_t this_va = arg_u32(ctx, 0);
        const char* s = arg_cstr(ctx, 1);
        uint32_t len = s ? (uint32_t)strlen(s) : 0u;
        MEM_W32(ctx, this_va, gcc33_str_alloc(s, len, len));
    } else if (strcmp(sym, "_ZNSsC1ERKSs") == 0) {
        uint32_t this_va = arg_u32(ctx, 0);
        uint32_t other_va = arg_u32(ctx, 1);
        uint32_t other_data = MEM_R32(ctx, other_va);
        const char* s = other_data ? (const char*)MEM_PTR(ctx, other_data) : "";
        uint32_t len = gcc33_str_length(other_data);
        MEM_W32(ctx, this_va, gcc33_str_alloc(s, len, len));
    } else if (strcmp(sym, "_ZNSs4_Rep10_M_destroyERKSaIcE") == 0) {
        uint32_t rep_va = arg_u32(ctx, 0);
        if (rep_va >= GUEST_HEAP_BASE && rep_va < GUEST_HEAP_BASE + GUEST_HEAP_SIZE) {
            guest_free(rep_va);
        }
    } else if (strcmp(sym, "_ZNSs6appendEPKcj") == 0) {
        uint32_t this_va = arg_u32(ctx, 0);
        uint32_t s_va = arg_u32(ctx, 1);
        uint32_t add_len = arg_u32(ctx, 2);
        uint32_t cur_data = MEM_R32(ctx, this_va);
        uint32_t cur_len = gcc33_str_length(cur_data);
        /* Snapshot source bytes before allocating/releasing in case s aliases cur_data */
        std::string combined;
        combined.reserve((size_t)cur_len + (size_t)add_len);
        if (cur_data && cur_len) combined.append((const char*)MEM_PTR(ctx, cur_data), cur_len);
        if (s_va && add_len) combined.append((const char*)MEM_PTR(ctx, s_va), add_len);
        uint32_t new_data = gcc33_str_alloc(combined.data(), (uint32_t)combined.size(), (uint32_t)combined.size());
        if (new_data) {
            gcc33_str_release_old(cur_data);
            MEM_W32(ctx, this_va, new_data);
        }
        ctx->eax = this_va;
    } else if (strcmp(sym, "_ZNSs7replaceEjjPKcj") == 0) {
        uint32_t this_va = arg_u32(ctx, 0);
        uint32_t pos = arg_u32(ctx, 1);
        uint32_t n1 = arg_u32(ctx, 2);
        uint32_t s_va = arg_u32(ctx, 3);
        uint32_t n2 = arg_u32(ctx, 4);
        uint32_t cur_data = MEM_R32(ctx, this_va);
        uint32_t cur_len = gcc33_str_length(cur_data);
        if (pos > cur_len) pos = cur_len;
        if (n1 > cur_len - pos) n1 = cur_len - pos;
        const char* cur_ptr = cur_data ? (const char*)MEM_PTR(ctx, cur_data) : "";
        std::string rep_str;
        rep_str.reserve((size_t)(cur_len - n1) + (size_t)n2);
        if (pos > 0) rep_str.append(cur_ptr, pos);
        if (s_va && n2 > 0) rep_str.append((const char*)MEM_PTR(ctx, s_va), n2);
        if (pos + n1 < cur_len) rep_str.append(cur_ptr + pos + n1, cur_len - (pos + n1));
        uint32_t new_data = gcc33_str_alloc(rep_str.data(), (uint32_t)rep_str.size(), (uint32_t)rep_str.size());
        if (new_data) {
            gcc33_str_release_old(cur_data);
            MEM_W32(ctx, this_va, new_data);
        }
        ctx->eax = this_va;
    } else {
        fprintf(stderr, "[WARN] Unhandled PLT import: %s\n", sym);
        ctx->eax = 0;
    }

    ctx->esp += 4u;
}
