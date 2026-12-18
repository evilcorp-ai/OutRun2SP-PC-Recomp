#include "runtime/gl_shim.h"
#include "runtime/guest_mem.h"
#include "runtime/input.h"
#include "recomp/dispatch.h"
#include "recomp/mem.h"

#include <windows.h>
#include <mmsystem.h>
#include <gl/GL.h>
#include <gl/GLU.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <string>
#include <unordered_set>
#include <vector>

#ifndef GL_ARRAY_BUFFER
#define GL_ARRAY_BUFFER 0x8892u
#endif
#ifndef GL_ELEMENT_ARRAY_BUFFER
#define GL_ELEMENT_ARRAY_BUFFER 0x8893u
#endif
#ifndef GL_PROGRAM_UNDER_NATIVE_LIMITS_ARB
#define GL_PROGRAM_UNDER_NATIVE_LIMITS_ARB 0x88B6u
#endif
#ifndef GL_BGR_EXT
#define GL_BGR_EXT 0x80E0u
#endif

namespace {

int      g_headless = 0;
int      g_gl_debug = 0;
int      g_gl_err_count = 0;
float    g_bloom_strength = 0.30f;
int      g_aspect_mode = 0; /* 0 = auto (fill 16:10..16:9, pillarbox/letterbox ultrawide & 4:3), 1 = fit 5:3, 2 = stretch */
int      g_shader_patch_logged = 0;
bool     g_timer_period_active = false;
GLfloat  g_guest_clear_color[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
bool     g_in_begin_end = false;
HWND     g_hwnd = nullptr;
HDC      g_hdc = nullptr;
HGLRC    g_hglrc = nullptr;

int      g_cfg_w = 1280;
int      g_cfg_h = 768;
int      g_cfg_fullscreen = 0;
int      g_cfg_vsync = 1;
int      g_max_frames = 0;
int      g_capture_frame = 0;
char     g_capture_path[512] = {};
struct CapturePoint {
    int  frame;
    char path[512];
};
CapturePoint g_extra_captures[8] = {};
int      g_extra_capture_count = 0;

int      g_client_w = 1280;
int      g_client_h = 768;
bool     g_is_fullscreen = false;
WINDOWPLACEMENT g_saved_wp = { sizeof(WINDOWPLACEMENT) };
DWORD    g_saved_style = WS_OVERLAPPEDWINDOW;

uint64_t g_frame_count = 0;
bool     g_close_requested = false;
LARGE_INTEGER g_qpc_freq = {};
LARGE_INTEGER g_fps_last_qpc = {};
LARGE_INTEGER g_next_frame_qpc = {};
uint64_t g_fps_last_frame = 0;

uint32_t g_bound_array_buffer = 0;
uint32_t g_bound_element_buffer = 0;
uint32_t g_bound_fbo = 0;
uint32_t g_bound_tex_2d = 0;
GLint    g_logical_viewport[4] = { 0, 0, 1280, 768 };
GLint    g_logical_scissor[4]  = { 0, 0, 1280, 768 };

struct SavedGlAttrib {
    GLbitfield mask;
    GLint      viewport[4];
    GLint      scissor[4];
};
SavedGlAttrib g_attrib_stack[32] = {};
int           g_attrib_sp = 0;

uint32_t g_glut_kbd_cb = 0;
uint32_t g_glut_special_cb = 0;
uint32_t g_next_prog_id = 1u;
std::unordered_set<uint32_t> g_headless_programs;

/* WGL & OpenGL extension function pointers */
typedef BOOL (WINAPI *PFN_wglSwapIntervalEXT)(int);
typedef void (APIENTRY *PFN_glActiveTexture)(GLenum);
typedef void (APIENTRY *PFN_glClientActiveTexture)(GLenum);
typedef void (APIENTRY *PFN_glBlendColor)(GLclampf, GLclampf, GLclampf, GLclampf);
typedef void (APIENTRY *PFN_glBlendEquation)(GLenum);
typedef void (APIENTRY *PFN_glGenBuffers)(GLsizei, GLuint*);
typedef void (APIENTRY *PFN_glDeleteBuffers)(GLsizei, const GLuint*);
typedef void (APIENTRY *PFN_glBindBuffer)(GLenum, GLuint);
typedef void (APIENTRY *PFN_glBufferData)(GLenum, ptrdiff_t, const void*, GLenum);
typedef void (APIENTRY *PFN_glGenFramebuffers)(GLsizei, GLuint*);
typedef void (APIENTRY *PFN_glDeleteFramebuffers)(GLsizei, const GLuint*);
typedef void (APIENTRY *PFN_glBindFramebuffer)(GLenum, GLuint);
typedef void (APIENTRY *PFN_glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef void (APIENTRY *PFN_glCompressedTexImage2D)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void*);
typedef void (APIENTRY *PFN_glVertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*);
typedef void (APIENTRY *PFN_glEnableVertexAttribArray)(GLuint);
typedef void (APIENTRY *PFN_glDisableVertexAttribArray)(GLuint);
typedef void (APIENTRY *PFN_glPointParameterf)(GLenum, GLfloat);
typedef void (APIENTRY *PFN_glPointParameterfv)(GLenum, const GLfloat*);
typedef void (APIENTRY *PFN_glSecondaryColor3ub)(GLubyte, GLubyte, GLubyte);
typedef void (APIENTRY *PFN_glClampColor)(GLenum, GLenum);

typedef void (APIENTRY *PFN_glGenProgramsARB)(GLsizei, GLuint*);
typedef void (APIENTRY *PFN_glBindProgramARB)(GLenum, GLuint);
typedef GLboolean (APIENTRY *PFN_glIsProgramARB)(GLuint);
typedef void (APIENTRY *PFN_glProgramStringARB)(GLenum, GLenum, GLsizei, const void*);
typedef void (APIENTRY *PFN_glProgramLocalParameter4fARB)(GLenum, GLuint, GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (APIENTRY *PFN_glProgramLocalParameter4fvARB)(GLenum, GLuint, const GLfloat*);
typedef void (APIENTRY *PFN_glGetProgramivARB)(GLenum, GLenum, GLint*);

typedef void (APIENTRY *PFN_glGenProgramsNV)(GLsizei, GLuint*);
typedef void (APIENTRY *PFN_glDeleteProgramsNV)(GLsizei, const GLuint*);
typedef void (APIENTRY *PFN_glBindProgramNV)(GLenum, GLuint);
typedef GLboolean (APIENTRY *PFN_glIsProgramNV)(GLuint);
typedef void (APIENTRY *PFN_glLoadProgramNV)(GLenum, GLuint, GLsizei, const GLubyte*);
typedef void (APIENTRY *PFN_glProgramParameter4fNV)(GLenum, GLuint, GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (APIENTRY *PFN_glProgramParameter4fvNV)(GLenum, GLuint, const GLfloat*);
typedef void (APIENTRY *PFN_glProgramParameters4fvNV)(GLenum, GLuint, GLuint, const GLfloat*);
typedef void (APIENTRY *PFN_glTrackMatrixNV)(GLenum, GLuint, GLenum, GLenum);

typedef void (APIENTRY *PFN_glGenOcclusionQueriesNV)(GLsizei, GLuint*);
typedef void (APIENTRY *PFN_glBeginOcclusionQueryNV)(GLuint);
typedef void (APIENTRY *PFN_glEndOcclusionQueryNV)(void);
typedef void (APIENTRY *PFN_glGetOcclusionQueryuivNV)(GLuint, GLenum, GLuint*);

PFN_wglSwapIntervalEXT             p_wglSwapIntervalEXT = nullptr;
PFN_glActiveTexture                p_glActiveTexture = nullptr;
PFN_glClientActiveTexture          p_glClientActiveTexture = nullptr;
PFN_glBlendColor                   p_glBlendColor = nullptr;
PFN_glBlendEquation                p_glBlendEquation = nullptr;
PFN_glGenBuffers                   p_glGenBuffers = nullptr;
PFN_glDeleteBuffers                p_glDeleteBuffers = nullptr;
PFN_glBindBuffer                   p_glBindBuffer = nullptr;
PFN_glBufferData                   p_glBufferData = nullptr;
PFN_glGenFramebuffers              p_glGenFramebuffers = nullptr;
PFN_glDeleteFramebuffers           p_glDeleteFramebuffers = nullptr;
PFN_glBindFramebuffer              p_glBindFramebuffer = nullptr;
PFN_glFramebufferTexture2D         p_glFramebufferTexture2D = nullptr;
PFN_glCompressedTexImage2D         p_glCompressedTexImage2D = nullptr;
PFN_glVertexAttribPointer          p_glVertexAttribPointer = nullptr;
PFN_glEnableVertexAttribArray      p_glEnableVertexAttribArray = nullptr;
PFN_glDisableVertexAttribArray     p_glDisableVertexAttribArray = nullptr;
PFN_glPointParameterf              p_glPointParameterf = nullptr;
PFN_glPointParameterfv             p_glPointParameterfv = nullptr;
PFN_glSecondaryColor3ub            p_glSecondaryColor3ub = nullptr;
PFN_glClampColor                   p_glClampColor = nullptr;

PFN_glGenProgramsARB               p_glGenProgramsARB = nullptr;
PFN_glBindProgramARB               p_glBindProgramARB = nullptr;
PFN_glIsProgramARB                 p_glIsProgramARB = nullptr;
PFN_glProgramStringARB             p_glProgramStringARB = nullptr;
PFN_glProgramLocalParameter4fARB   p_glProgramLocalParameter4fARB = nullptr;
PFN_glProgramLocalParameter4fvARB  p_glProgramLocalParameter4fvARB = nullptr;
PFN_glGetProgramivARB              p_glGetProgramivARB = nullptr;

PFN_glGenProgramsNV                p_glGenProgramsNV = nullptr;
PFN_glDeleteProgramsNV             p_glDeleteProgramsNV = nullptr;
PFN_glBindProgramNV                p_glBindProgramNV = nullptr;
PFN_glIsProgramNV                  p_glIsProgramNV = nullptr;
PFN_glLoadProgramNV                p_glLoadProgramNV = nullptr;
PFN_glProgramParameter4fNV         p_glProgramParameter4fNV = nullptr;
PFN_glProgramParameter4fvNV        p_glProgramParameter4fvNV = nullptr;
PFN_glProgramParameters4fvNV       p_glProgramParameters4fvNV = nullptr;
PFN_glTrackMatrixNV                p_glTrackMatrixNV = nullptr;

PFN_glGenOcclusionQueriesNV        p_glGenOcclusionQueriesNV = nullptr;
PFN_glBeginOcclusionQueryNV        p_glBeginOcclusionQueryNV = nullptr;
PFN_glEndOcclusionQueryNV          p_glEndOcclusionQueryNV = nullptr;
PFN_glGetOcclusionQueryuivNV       p_glGetOcclusionQueryuivNV = nullptr;

void compute_fbo0_box(int* out_x, int* out_y, int* out_w, int* out_h) {
    int cw = g_client_w > 0 ? g_client_w : 1;
    int ch = g_client_h > 0 ? g_client_h : 1;
    const double target_ar = 1280.0 / 768.0; /* 5:3 = 1.6667 */
    const double win_ar = (double)cw / (double)ch;

    bool preserve_ar = false;
    if (g_aspect_mode == 1) {
        preserve_ar = true;
    } else if (g_aspect_mode == 0) {
        /* Auto: fill standard 16:10..16:9 displays edge-to-edge; pillarbox/letterbox ultrawide (21:9, 32:9) & 4:3 */
        preserve_ar = (win_ar < 1.50 || win_ar > 1.85);
    }

    if (!preserve_ar) {
        *out_x = 0;
        *out_y = 0;
        *out_w = cw;
        *out_h = ch;
        return;
    }

    int box_w = cw;
    int box_h = ch;
    if (win_ar > target_ar) {
        box_w = std::max(1, (int)((double)ch * target_ar + 0.5));
    } else {
        box_h = std::max(1, (int)((double)cw / target_ar + 0.5));
    }
    *out_x = (cw - box_w) / 2;
    *out_y = (ch - box_h) / 2;
    *out_w = box_w;
    *out_h = box_h;
}

void apply_active_viewport() {
    if (!g_hglrc) return;
    if (g_bound_fbo == 0u) {
        int bx = 0, by = 0, bw = 1, bh = 1;
        compute_fbo0_box(&bx, &by, &bw, &bh);
        GLint sx = bx + (GLint)((int64_t)g_logical_viewport[0] * bw / 1280);
        GLint sy = by + (GLint)((int64_t)g_logical_viewport[1] * bh / 768);
        GLsizei sw = (GLsizei)((int64_t)g_logical_viewport[2] * bw / 1280);
        GLsizei sh = (GLsizei)((int64_t)g_logical_viewport[3] * bh / 768);
        glViewport(sx, sy, sw > 0 ? sw : 1, sh > 0 ? sh : 1);
    } else {
        GLsizei vw = g_logical_viewport[2] > 0 ? g_logical_viewport[2] : 1;
        GLsizei vh = g_logical_viewport[3] > 0 ? g_logical_viewport[3] : 1;
        glViewport(g_logical_viewport[0], g_logical_viewport[1], vw, vh);
    }
}

void apply_active_scissor() {
    if (!g_hglrc) return;
    if (g_bound_fbo == 0u) {
        int bx = 0, by = 0, bw = 1, bh = 1;
        compute_fbo0_box(&bx, &by, &bw, &bh);
        GLint sx = bx + (GLint)((int64_t)g_logical_scissor[0] * bw / 1280);
        GLint sy = by + (GLint)((int64_t)g_logical_scissor[1] * bh / 768);
        GLsizei sw = (GLsizei)((int64_t)g_logical_scissor[2] * bw / 1280);
        GLsizei sh = (GLsizei)((int64_t)g_logical_scissor[3] * bh / 768);
        glScissor(sx, sy, sw > 0 ? sw : 1, sh > 0 ? sh : 1);
    } else {
        GLsizei sw = g_logical_scissor[2] > 0 ? g_logical_scissor[2] : 1;
        GLsizei sh = g_logical_scissor[3] > 0 ? g_logical_scissor[3] : 1;
        glScissor(g_logical_scissor[0], g_logical_scissor[1], sw, sh);
    }
}

void sync_client_rect_from_hwnd(HWND hwnd, bool update_gl_viewport) {
    if (!hwnd || IsIconic(hwnd)) return;
    RECT crc = {};
    if (GetClientRect(hwnd, &crc)) {
        int cw = crc.right - crc.left;
        int ch = crc.bottom - crc.top;
        if (cw > 0 && ch > 0) {
            bool changed = (cw != g_client_w || ch != g_client_h);
            g_client_w = cw;
            g_client_h = ch;
            if (changed && update_gl_viewport && g_hglrc && g_bound_fbo == 0u && !g_in_begin_end) {
                apply_active_viewport();
            }
        }
    }
}

void toggle_fullscreen() {
    if (!g_hwnd) return;
    DWORD style = (DWORD)GetWindowLongA(g_hwnd, GWL_STYLE);
    if (!g_is_fullscreen) {
        g_saved_style = style;
        GetWindowPlacement(g_hwnd, &g_saved_wp);
        MONITORINFO mi = { sizeof(mi) };
        if (GetMonitorInfoA(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            SetWindowLongA(g_hwnd, GWL_STYLE, (LONG)(style & ~WS_OVERLAPPEDWINDOW));
            SetWindowPos(g_hwnd, HWND_TOP,
                         mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            g_is_fullscreen = true;
        }
    } else {
        SetWindowLongA(g_hwnd, GWL_STYLE, (LONG)(g_saved_style | WS_OVERLAPPEDWINDOW));
        SetWindowPlacement(g_hwnd, &g_saved_wp);
        SetWindowPos(g_hwnd, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_is_fullscreen = false;
    }
    sync_client_rect_from_hwnd(g_hwnd, true);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) {
            int nw = LOWORD(lParam);
            int nh = HIWORD(lParam);
            if (nw > 0 && nh > 0) {
                g_client_w = nw;
                g_client_h = nh;
                if (g_hglrc && g_bound_fbo == 0u && !g_in_begin_end) {
                    apply_active_viewport();
                }
            }
        }
        return 0;
    case 0x02E0: /* WM_DPICHANGED */
        if (!g_is_fullscreen && lParam) {
            const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
            SetWindowPos(hwnd, nullptr,
                         suggested->left, suggested->top,
                         suggested->right - suggested->left,
                         suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        sync_client_rect_from_hwnd(hwnd, true);
        return 0;
    case WM_DISPLAYCHANGE:
    case WM_EXITSIZEMOVE:
        sync_client_rect_from_hwnd(hwnd, true);
        break;
    case WM_KEYDOWN:
        if (wParam == VK_F11 || (wParam == VK_RETURN && (GetKeyState(VK_MENU) & 0x8000))) {
            toggle_fullscreen();
            return 0;
        }
        if (wParam == VK_ESCAPE) {
            g_close_requested = true;
            return 0;
        }
        break;
    case WM_SYSKEYDOWN:
        if (wParam == VK_RETURN && (lParam & (1L << 29))) {
            toggle_fullscreen();
            return 0;
        }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_DEVICECHANGE:
        input_notify_device_change();
        break;
    case WM_CLOSE:
    case WM_DESTROY:
        g_close_requested = true;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

void resolve_gl_extensions() {
    auto gp = [](const char* name) -> PROC { return wglGetProcAddress(name); };
    p_wglSwapIntervalEXT            = (PFN_wglSwapIntervalEXT)gp("wglSwapIntervalEXT");
    p_glActiveTexture               = (PFN_glActiveTexture)gp("glActiveTexture");
    p_glClientActiveTexture         = (PFN_glClientActiveTexture)gp("glClientActiveTexture");
    p_glBlendColor                  = (PFN_glBlendColor)gp("glBlendColor");
    p_glBlendEquation               = (PFN_glBlendEquation)gp("glBlendEquation");
    p_glGenBuffers                  = (PFN_glGenBuffers)gp("glGenBuffers");
    p_glDeleteBuffers               = (PFN_glDeleteBuffers)gp("glDeleteBuffers");
    p_glBindBuffer                  = (PFN_glBindBuffer)gp("glBindBuffer");
    p_glBufferData                  = (PFN_glBufferData)gp("glBufferData");
    p_glGenFramebuffers             = (PFN_glGenFramebuffers)gp("glGenFramebuffersEXT");
    p_glDeleteFramebuffers          = (PFN_glDeleteFramebuffers)gp("glDeleteFramebuffersEXT");
    p_glBindFramebuffer             = (PFN_glBindFramebuffer)gp("glBindFramebufferEXT");
    p_glFramebufferTexture2D        = (PFN_glFramebufferTexture2D)gp("glFramebufferTexture2DEXT");
    p_glCompressedTexImage2D        = (PFN_glCompressedTexImage2D)gp("glCompressedTexImage2DARB");
    p_glVertexAttribPointer         = (PFN_glVertexAttribPointer)gp("glVertexAttribPointerARB");
    p_glEnableVertexAttribArray     = (PFN_glEnableVertexAttribArray)gp("glEnableVertexAttribArrayARB");
    p_glDisableVertexAttribArray    = (PFN_glDisableVertexAttribArray)gp("glDisableVertexAttribArrayARB");
    p_glPointParameterf             = (PFN_glPointParameterf)gp("glPointParameterf");
    p_glPointParameterfv            = (PFN_glPointParameterfv)gp("glPointParameterfv");
    p_glSecondaryColor3ub           = (PFN_glSecondaryColor3ub)gp("glSecondaryColor3ub");
    p_glClampColor                  = (PFN_glClampColor)gp("glClampColor");
    if (!p_glClampColor) {
        p_glClampColor              = (PFN_glClampColor)gp("glClampColorARB");
    }

    p_glGenProgramsARB              = (PFN_glGenProgramsARB)gp("glGenProgramsARB");
    p_glBindProgramARB              = (PFN_glBindProgramARB)gp("glBindProgramARB");
    p_glIsProgramARB                = (PFN_glIsProgramARB)gp("glIsProgramARB");
    p_glProgramStringARB            = (PFN_glProgramStringARB)gp("glProgramStringARB");
    p_glProgramLocalParameter4fARB  = (PFN_glProgramLocalParameter4fARB)gp("glProgramLocalParameter4fARB");
    p_glProgramLocalParameter4fvARB = (PFN_glProgramLocalParameter4fvARB)gp("glProgramLocalParameter4fvARB");
    p_glGetProgramivARB             = (PFN_glGetProgramivARB)gp("glGetProgramivARB");

    p_glGenProgramsNV               = (PFN_glGenProgramsNV)gp("glGenProgramsNV");
    p_glDeleteProgramsNV            = (PFN_glDeleteProgramsNV)gp("glDeleteProgramsNV");
    p_glBindProgramNV               = (PFN_glBindProgramNV)gp("glBindProgramNV");
    p_glIsProgramNV                 = (PFN_glIsProgramNV)gp("glIsProgramNV");
    p_glLoadProgramNV               = (PFN_glLoadProgramNV)gp("glLoadProgramNV");
    p_glProgramParameter4fNV        = (PFN_glProgramParameter4fNV)gp("glProgramParameter4fNV");
    p_glProgramParameter4fvNV       = (PFN_glProgramParameter4fvNV)gp("glProgramParameter4fvNV");
    p_glProgramParameters4fvNV      = (PFN_glProgramParameters4fvNV)gp("glProgramParameters4fvNV");
    p_glTrackMatrixNV               = (PFN_glTrackMatrixNV)gp("glTrackMatrixNV");

    p_glGenOcclusionQueriesNV       = (PFN_glGenOcclusionQueriesNV)gp("glGenOcclusionQueriesNV");
    p_glBeginOcclusionQueryNV       = (PFN_glBeginOcclusionQueryNV)gp("glBeginOcclusionQueryNV");
    p_glEndOcclusionQueryNV         = (PFN_glEndOcclusionQueryNV)gp("glEndOcclusionQueryNV");
    p_glGetOcclusionQueryuivNV      = (PFN_glGetOcclusionQueryuivNV)gp("glGetOcclusionQueryuivNV");
}

std::string replace_all_str(std::string s, const std::string& from, const std::string& to) {
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.length(), to);
        pos += to.length();
    }
    return s;
}

std::string patch_vp2_for_modern_nvidia(const char* src, int len) {
    std::string s(src, (size_t)len);

    /* Clamp specular vertex outputs (o[COL1]/o[BFC1]) to [0..1] like NV40 fixed-point */
    s = replace_all_str(s,
        "MUL o[COL1].xyz, R0.z, c[132];\r\nMUL o[BFC1].xyz, R0.z, c[132];",
        "MUL R14.xyz, R0.z, c[132];\r\nMIN R14.xyz, R14, c[100].wwww;\r\nMAX R14.xyz, R14, c[100].xxxx;\r\nMOV o[COL1].xyz, R14;\r\nMOV o[BFC1].xyz, R14;");
    s = replace_all_str(s,
        "MUL o[COL1].xyz, R0.z, c[132];\nMUL o[BFC1].xyz, R0.z, c[132];",
        "MUL R14.xyz, R0.z, c[132];\nMIN R14.xyz, R14, c[100].wwww;\nMAX R14.xyz, R14, c[100].xxxx;\nMOV o[COL1].xyz, R14;\nMOV o[BFC1].xyz, R14;");
    s = replace_all_str(s,
        "MUL\to[COL1], R0.z, c[132].xyzw;",
        "MUL\tR14, R0.z, c[132].xyzw;\nMIN\tR14, R14, c[100].wwww;\nMAX\tR14, R14, c[100].xxxx;\nMOV\to[COL1], R14;");
    s = replace_all_str(s,
        "MUL o[COL1], R0.z, c[132].xyzw;",
        "MUL R14, R0.z, c[132].xyzw;\nMIN R14, R14, c[100].wwww;\nMAX R14, R14, c[100].xxxx;\nMOV o[COL1], R14;");

    return s;
}

std::string patch_arbfp_for_modern_nvidia(const char* src, int len) {
    std::string s(src, (size_t)len);

    if (s.find("ps_glow_overlap") != std::string::npos) {
        char buf[512];
        snprintf(buf, sizeof(buf),
                 "!!ARBfp1.0\n"
                 "OPTION NV_fragment_program2;\n"
                 "TEMP t0;\n"
                 "PARAM bloomScale = { %.4f, %.4f, %.4f, 1.0 };\n"
                 "TEX t0, fragment.texcoord[0], texture[0], 2D;\n"
                 "MUL_SAT result.color, t0, bloomScale;\n"
                 "END\n",
                 g_bloom_strength, g_bloom_strength, g_bloom_strength);
        if (!g_shader_patch_logged) {
            g_shader_patch_logged = 1;
            fprintf(stderr, "[GL] Modern NVIDIA shader fixes active (VP2/FP COL0+COL1 clamp, soft specular rolloff, bloom=%.2f)\n",
                    g_bloom_strength);
        }
        return std::string(buf);
    }

    /* Patch 1: NV40 hardware clamped vertex COL0/COL1 interpolators to [0..1] before fragment entry */
    s = replace_all_str(s, "MOV\tpc,fragment.color.primary;", "MOV_SAT\tpc,fragment.color.primary;");
    s = replace_all_str(s, "MOV pc,fragment.color.primary;", "MOV_SAT pc,fragment.color.primary;");
    s = replace_all_str(s, "MOV\tsc,fragment.color.secondary;", "MOV_SAT\tsc,fragment.color.secondary;");
    s = replace_all_str(s, "MOV sc,fragment.color.secondary;", "MOV_SAT sc,fragment.color.secondary;");

    /* Patch 2: Clamp road-specular 4x blowout on modern FP32 RTX pipelines */
    s = replace_all_str(s, "MUL_SAT\tsc.xyz,sc,4;", "MUL_SAT\tsc.xyz,sc,1.6;");
    s = replace_all_str(s, "MUL_SAT sc.xyz,sc,4;", "MUL_SAT sc.xyz,sc,1.6;");

    /* Patch 3: Soft screen-blend specular rolloff in psd/*.fp so high sun specular doesn't hard-clip road asphalt to white */
    s = replace_all_str(s,
        "ADD_SAT r0.rgb,r0,D;",
        "MUL_SAT D.rgb,D,0.55;\nSUB_SAT Q0.rgb,one,r0;\nMAD_SAT r0.rgb,Q0,D,r0;");
    s = replace_all_str(s,
        "ADD_SAT\tr0.rgb,r0,D;",
        "MUL_SAT\tD.rgb,D,0.55;\nSUB_SAT\tQ0.rgb,one,r0;\nMAD_SAT\tr0.rgb,Q0,D,r0;");
    s = replace_all_str(s,
        "MAD r0.rgb,r0,fog.wwww,sc;",
        "MUL_SAT sc.rgb,sc,0.55;\nMAD_SAT r0.rgb,r0,fog.wwww,sc;");
    s = replace_all_str(s,
        "MAD\tr0.rgb,r0,fog.wwww,sc;",
        "MUL_SAT\tsc.rgb,sc,0.55;\nMAD_SAT\tr0.rgb,r0,fog.wwww,sc;");

    /* Patch 4: Clamp ps_glow_extract output to [0..1] so negative/over-bright values don't wrap */
    if (s.find("ps_glow_extract") != std::string::npos) {
        s = replace_all_str(s, "SUB\t\tresult.color.rgb, r0, r1;", "SUB_SAT\t\tresult.color.rgb, r0, r1;");
        s = replace_all_str(s, "SUB\tresult.color.rgb, r0, r1;", "SUB_SAT\tresult.color.rgb, r0, r1;");
        s = replace_all_str(s, "SUB result.color.rgb, r0, r1;", "SUB_SAT result.color.rgb, r0, r1;");
    }

    return s;
}

std::string translate_fp2_to_arbfp(const char* src, int len) {
    std::string s(src, (size_t)len);
    if (s.find("ps_speedblur") != std::string::npos || s.find("DECLARE c10") != std::string::npos) {
        return
            "!!ARBfp1.0\n"
            "PARAM c0 = { 0.0625, 0.0625, 0.0625, 0.0625 };\n"
            "PARAM c1 = { 1.0, 1.0, 1.0, 1.0 };\n"
            "PARAM c2 = { 1.0, 0.0, 0.0, 0.0 };\n"
            "PARAM c10 = { 4.0, 0.0, 0.0, 1.0 };\n"
            "TEMP R1, R2, R3, R4, R5;\n"
            "TEX R2, fragment.texcoord[2], texture[2], 2D;\n"
            "TEX R3, fragment.texcoord[3], texture[3], 2D;\n"
            "SUB R4, c1.x, R3.w;\n"
            "MUL R1, R4.w, c10.x;\n"
            "SUB R5, c1.x, R3.z;\n"
            "MAD R1, R5, c0, R1;\n"
            "DP3 R1, R1, c2;\n"
            "MOV result.color.xyz, R2;\n"
            "MUL result.color.w, R1.w, fragment.color.primary.w;\n"
            "END\n";
    }
    if (s.find("TEX3") != std::string::npos) {
        return
            "!!ARBfp1.0\n"
            "TEMP R0, R1, R2, R3;\n"
            "TEX R0, fragment.texcoord[0], texture[0], 2D;\n"
            "TEX R1, fragment.texcoord[1], texture[1], 2D;\n"
            "TEX R2, fragment.texcoord[2], texture[2], 2D;\n"
            "TEX R3, fragment.texcoord[3], texture[3], 2D;\n"
            "MUL R0, R0, fragment.color.primary;\n"
            "MUL R0, R1, R0;\n"
            "MUL R0, R2, R0;\n"
            "MUL result.color, R3, R0;\n"
            "END\n";
    }
    if (s.find("TEX2") != std::string::npos) {
        return
            "!!ARBfp1.0\n"
            "TEMP R0, R1, R2;\n"
            "TEX R0, fragment.texcoord[0], texture[0], 2D;\n"
            "TEX R1, fragment.texcoord[1], texture[1], 2D;\n"
            "TEX R2, fragment.texcoord[2], texture[2], 2D;\n"
            "MUL R0, R0, fragment.color.primary;\n"
            "MUL R0, R1, R0;\n"
            "MUL result.color, R2, R0;\n"
            "END\n";
    }
    if (s.find("TEX1") != std::string::npos) {
        return
            "!!ARBfp1.0\n"
            "TEMP R0, R1;\n"
            "TEX R0, fragment.texcoord[0], texture[0], 2D;\n"
            "TEX R1, fragment.texcoord[1], texture[1], 2D;\n"
            "MUL R0, R0, fragment.color.primary;\n"
            "MUL result.color, R1, R0;\n"
            "END\n";
    }
    if (s.find("TEX0") != std::string::npos) {
        return
            "!!ARBfp1.0\n"
            "TEMP R0;\n"
            "TEX R0, fragment.texcoord[0], texture[0], 2D;\n"
            "MUL result.color, fragment.color.primary, R0;\n"
            "END\n";
    }
    return
        "!!ARBfp1.0\n"
        "MOV result.color, fragment.color.primary;\n"
        "END\n";
}

void ensure_gl_window() {
    if (g_headless || g_hglrc) return;

    /* Ensure Per-Monitor V2 DPI awareness before any Win32 metrics/window calls (Windows 10 & 11) */
    HMODULE user32 = GetModuleHandleA("user32.dll");
    typedef BOOL (WINAPI *PFN_SetProcessDpiAwarenessContext)(HANDLE);
    typedef UINT (WINAPI *PFN_GetDpiForSystem)(void);
    typedef UINT (WINAPI *PFN_GetDpiForWindow)(HWND);
    typedef BOOL (WINAPI *PFN_AdjustWindowRectExForDpi)(LPRECT, DWORD, BOOL, DWORD, UINT);
    auto fn_set_dpi_ctx = user32 ? reinterpret_cast<PFN_SetProcessDpiAwarenessContext>(
        GetProcAddress(user32, "SetProcessDpiAwarenessContext")) : nullptr;
    auto fn_get_sys_dpi = user32 ? reinterpret_cast<PFN_GetDpiForSystem>(
        GetProcAddress(user32, "GetDpiForSystem")) : nullptr;
    auto fn_get_wnd_dpi = user32 ? reinterpret_cast<PFN_GetDpiForWindow>(
        GetProcAddress(user32, "GetDpiForWindow")) : nullptr;
    auto fn_adj_rect_dpi = user32 ? reinterpret_cast<PFN_AdjustWindowRectExForDpi>(
        GetProcAddress(user32, "AdjustWindowRectExForDpi")) : nullptr;
    if (fn_set_dpi_ctx) {
        if (!fn_set_dpi_ctx(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4)))) {
            fn_set_dpi_ctx(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-3)));
        }
    }

    WNDCLASSA wc = {};
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.hCursor = LoadCursorA(nullptr, IDC_ARROW);
    wc.lpszClassName = "OutRun2SPRecompWnd";
    RegisterClassA(&wc);

    UINT target_dpi = fn_get_sys_dpi ? fn_get_sys_dpi() : 96u;
    if (target_dpi == 0u) target_dpi = 96u;

    POINT pt_zero = { 0, 0 };
    MONITORINFO mi = { sizeof(mi) };
    bool have_mi = GetMonitorInfoA(MonitorFromPoint(pt_zero, MONITOR_DEFAULTTOPRIMARY), &mi) != FALSE;

    int req_w = g_cfg_w > 0 ? g_cfg_w : 1280;
    int req_h = g_cfg_h > 0 ? g_cfg_h : 768;
    const DWORD wnd_style = WS_OVERLAPPEDWINDOW;

    auto calc_outer_rect = [&](int cw, int ch) -> RECT {
        RECT r = { 0, 0, cw, ch };
        if (fn_adj_rect_dpi) {
            fn_adj_rect_dpi(&r, wnd_style, FALSE, 0, target_dpi);
        } else {
            AdjustWindowRectEx(&r, wnd_style, FALSE, 0);
        }
        return r;
    };

    RECT rc = calc_outer_rect(req_w, req_h);
    int win_x = CW_USEDEFAULT;
    int win_y = CW_USEDEFAULT;
    if (have_mi && !g_cfg_fullscreen) {
        int work_w = mi.rcWork.right - mi.rcWork.left;
        int work_h = mi.rcWork.bottom - mi.rcWork.top;
        int border_w = (rc.right - rc.left) - req_w;
        int border_h = (rc.bottom - rc.top) - req_h;
        int max_cw = work_w - border_w;
        int max_ch = work_h - border_h;
        if (max_cw >= 320 && max_ch >= 240 && (req_w > max_cw || req_h > max_ch)) {
            double scale_w = (double)max_cw / (double)req_w;
            double scale_h = (double)max_ch / (double)req_h;
            double scale = scale_w < scale_h ? scale_w : scale_h;
            req_w = std::max(320, (int)(req_w * scale));
            req_h = std::max(240, (int)(req_h * scale));
            rc = calc_outer_rect(req_w, req_h);
        }
        int outer_w = rc.right - rc.left;
        int outer_h = rc.bottom - rc.top;
        win_x = std::max((int)mi.rcWork.left, (int)mi.rcWork.left + (work_w - outer_w) / 2);
        win_y = std::max((int)mi.rcWork.top,  (int)mi.rcWork.top  + (work_h - outer_h) / 2);
    }

    g_client_w = req_w;
    g_client_h = req_h;
    g_hwnd = CreateWindowExA(
        0, wc.lpszClassName, "OutRun 2 SP SDX - Native Win64 Recomp",
        wnd_style | WS_VISIBLE,
        win_x, win_y,
        rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, wc.hInstance, nullptr);

    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);
    SetForegroundWindow(g_hwnd);
    SetFocus(g_hwnd);

    MSG msg;
    while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
        if (msg.message == WM_QUIT) g_close_requested = true;
    }

    /* Always read actual physical client pixels rather than overwriting with requested g_cfg_w/h */
    sync_client_rect_from_hwnd(g_hwnd, false);
    g_hdc = GetDC(g_hwnd);

    PIXELFORMATDESCRIPTOR pfd = {};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cAlphaBits = 8;
    pfd.cDepthBits = 24;
    pfd.cStencilBits = 8;
    int pf = ChoosePixelFormat(g_hdc, &pfd);
    SetPixelFormat(g_hdc, pf, &pfd);

    g_hglrc = wglCreateContext(g_hdc);
    wglMakeCurrent(g_hdc, g_hglrc);
    resolve_gl_extensions();
    if (p_glClampColor) {
        p_glClampColor(0x891Au, GL_TRUE); /* GL_CLAMP_VERTEX_COLOR */
        p_glClampColor(0x891Bu, GL_TRUE); /* GL_CLAMP_FRAGMENT_COLOR */
    }

    timeBeginPeriod(1);
    g_timer_period_active = true;
    if (p_wglSwapIntervalEXT) {
        p_wglSwapIntervalEXT(0);
    }

    QueryPerformanceFrequency(&g_qpc_freq);
    QueryPerformanceCounter(&g_fps_last_qpc);
    QueryPerformanceCounter(&g_next_frame_qpc);

    if (g_cfg_fullscreen) {
        toggle_fullscreen();
    }
    sync_client_rect_from_hwnd(g_hwnd, false);
    apply_active_viewport();

    UINT actual_dpi = (fn_get_wnd_dpi && g_hwnd) ? fn_get_wnd_dpi(g_hwnd) : target_dpi;
    const char* renderer_str = (const char*)glGetString(GL_RENDERER);
    const char* version_str = (const char*)glGetString(GL_VERSION);
    fprintf(stderr, "[GL] Renderer: %s | Version: %s | NV_VP=%s ARB_FP=%s\n",
            renderer_str ? renderer_str : "unknown",
            version_str ? version_str : "unknown",
            p_glLoadProgramNV ? "YES" : "NO",
            p_glProgramStringARB ? "YES" : "NO");
    fprintf(stderr, "[GL] Window: config=%dx%d client=%dx%d dpi=%u fullscreen=%d\n",
            g_cfg_w, g_cfg_h, g_client_w, g_client_h, (unsigned)actual_dpi, g_is_fullscreen ? 1 : 0);
    if (!p_glLoadProgramNV || !p_glProgramStringARB) {
        fprintf(stderr, "[GL] WARNING: Missing GL_NV_vertex_program2 / GL_ARB_fragment_program on '%s'. "
                        "Ensure display is connected to a discrete NVIDIA GPU (Windows Graphics Settings -> High performance).\n",
                renderer_str ? renderer_str : "unknown");
    }
}

void write_bmp_file(const char* path, int w, int h) {
    if (w <= 0 || h <= 0 || !path || !path[0]) return;
    int row_stride = (w * 3 + 3) & ~3;
    std::vector<uint8_t> pixels((size_t)row_stride * (size_t)h);

    uint32_t prev_fbo = g_bound_fbo;
    GLint prev_pack = 4;
    glGetIntegerv(GL_PACK_ALIGNMENT, &prev_pack);
    if (p_glBindFramebuffer) p_glBindFramebuffer(0x8D40u, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadBuffer(GL_BACK);
    glReadPixels(0, 0, w, h, GL_BGR_EXT, GL_UNSIGNED_BYTE, pixels.data());
    if (glGetError() != GL_NO_ERROR) {
        glReadBuffer(GL_FRONT);
        glReadPixels(0, 0, w, h, GL_BGR_EXT, GL_UNSIGNED_BYTE, pixels.data());
    }
    glPixelStorei(GL_PACK_ALIGNMENT, prev_pack);
    if (p_glBindFramebuffer) p_glBindFramebuffer(0x8D40u, prev_fbo);

    FILE* f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "[CAPTURE] Failed to open %s for writing\n", path);
        return;
    }

    BITMAPFILEHEADER bfh = {};
    BITMAPINFOHEADER bih = {};
    bfh.bfType = 0x4D42; /* 'BM' */
    bfh.bfOffBits = sizeof(bfh) + sizeof(bih);
    bfh.bfSize = bfh.bfOffBits + (DWORD)pixels.size();

    bih.biSize = sizeof(bih);
    bih.biWidth = w;
    bih.biHeight = h; /* bottom-up matches glReadPixels */
    bih.biPlanes = 1;
    bih.biBitCount = 24;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = (DWORD)pixels.size();

    fwrite(&bfh, sizeof(bfh), 1, f);
    fwrite(&bih, sizeof(bih), 1, f);
    fwrite(pixels.data(), 1, pixels.size(), f);
    fclose(f);
    fprintf(stderr, "[CAPTURE] Saved frame %llu (%dx%d) to %s\n",
            (unsigned long long)g_frame_count, w, h, path);
}

inline uint32_t arg_u32(const RecompContext* c, int i) { return MEM_R32(c, c->esp + 4u + (uint32_t)i * 4u); }
inline int32_t  arg_i32(const RecompContext* c, int i) { return (int32_t)arg_u32(c, i); }
inline float    arg_f32(const RecompContext* c, int i) { return MEM_RF32(c, c->esp + 4u + (uint32_t)i * 4u); }
inline double   arg_f64(const RecompContext* c, int byte_off) { return MEM_RF64(c, c->esp + 4u + (uint32_t)byte_off); }
inline void*    arg_ptr(const RecompContext* c, int i) { uint32_t va = arg_u32(c, i); return va ? MEM_PTR(c, va) : nullptr; }

inline const void* arg_vbo_ptr(const RecompContext* c, int i) {
    uint32_t v = arg_u32(c, i);
    if (g_bound_array_buffer != 0) {
        return reinterpret_cast<const void*>(static_cast<uintptr_t>(v));
    }
    return v ? MEM_PTR(c, v) : nullptr;
}

inline const void* arg_ibo_ptr(const RecompContext* c, int i) {
    uint32_t v = arg_u32(c, i);
    if (g_bound_element_buffer != 0) {
        return reinterpret_cast<const void*>(static_cast<uintptr_t>(v));
    }
    return v ? MEM_PTR(c, v) : nullptr;
}

bool patch_warning_texture_if_needed(GLenum target, GLint level, GLsizei w, GLsizei h,
                                     GLenum format, GLenum type, const void* pixels,
                                     std::vector<uint8_t>& out_buf) {
    if (target != GL_TEXTURE_2D || level != 0 || w != 1024 || h != 512 || !pixels) {
        return false;
    }

    int bpp = 0;
    if (type == 0x8365u || type == 0x8033u || type == 0x8366u ||
        type == 0x8034u || type == 0x8363u || type == GL_UNSIGNED_SHORT) {
        bpp = 2;
    } else if ((format == GL_RGBA || format == 0x80E1u) &&
               (type == GL_UNSIGNED_BYTE || type == 0x8367u || type == 0x8035u)) {
        bpp = 4;
    } else {
        return false;
    }

    const uint8_t* src = static_cast<const uint8_t*>(pixels);
    auto read_px = [&](const uint8_t* base, int ry, int x) -> uint32_t {
        size_t idx = ((size_t)ry * 1024u + (size_t)x) * (size_t)bpp;
        if (bpp == 2) {
            uint16_t v = 0;
            memcpy(&v, base + idx, 2);
            return (uint32_t)v;
        }
        uint32_t v = 0;
        memcpy(&v, base + idx, 4);
        return v;
    };
    auto write_px = [&](uint8_t* base, int ry, int x, uint32_t v) {
        size_t idx = ((size_t)ry * 1024u + (size_t)x) * (size_t)bpp;
        if (bpp == 2) {
            uint16_t v16 = (uint16_t)v;
            memcpy(base + idx, &v16, 2);
        } else {
            memcpy(base + idx, &v, 4);
        }
    };

    const uint64_t kExpectedHash = 0x910d33e49dc2e68aULL;
    int matched_flip = -1;
    for (int flip = 0; flip <= 1; ++flip) {
        uint64_t hval = 14695981039346656037ULL;
        for (int y = 144; y <= 158; ++y) {
            int ry = flip ? (511 - y) : y;
            for (int x = 488; x <= 676; ++x) {
                uint8_t bit = read_px(src, ry, x) ? 1u : 0u;
                hval ^= bit;
                hval *= 1099511628211ULL;
            }
        }
        for (int y = 364; y <= 378; ++y) {
            int ry = flip ? (511 - y) : y;
            for (int x = 465; x <= 540; ++x) {
                uint8_t bit = read_px(src, ry, x) ? 1u : 0u;
                hval ^= bit;
                hval *= 1099511628211ULL;
            }
        }
        if (hval == kExpectedHash) {
            matched_flip = flip;
            break;
        }
    }
    if (matched_flip < 0) {
        return false;
    }

    size_t byte_size = (size_t)w * (size_t)h * (size_t)bpp;
    out_buf.resize(byte_size);
    memcpy(out_buf.data(), src, byte_size);
    uint8_t* dst = out_buf.data();

    uint32_t white_val = (bpp == 2) ? 0xFFFFu : 0xFFFFFFFFu;
    for (int y = 144; y <= 158; ++y) {
        int ry = matched_flip ? (511 - y) : y;
        for (int x = 488; x <= 676; ++x) {
            uint32_t v = read_px(src, ry, x);
            if (v != 0) {
                white_val = v;
                break;
            }
        }
        if (white_val != 0) break;
    }

    /* Clear "SEGA CORPORATION" */
    for (int y = 142; y <= 160; ++y) {
        int ry = matched_flip ? (511 - y) : y;
        for (int x = 480; x <= 685; ++x) {
            write_px(dst, ry, x, 0u);
        }
    }

    struct GlyphBox {
        char ch;
        int  x0;
        int  x1;
        int  y0;
    };
    static const GlyphBox kGlyphs[] = {
        { 'E', 500, 508, 144 },
        { 'V', 300, 309, 188 },
        { 'I', 647, 650, 144 },
        { 'L', 334, 342, 188 },
        { 'C', 548, 556, 144 },
        { 'O', 560, 569, 144 },
        { 'R', 572, 580, 144 },
        { 'P', 584, 592, 144 },
        { '.', 698, 699, 188 },
        { 'A', 524, 533, 144 },
        { 'i',   0,   1,   0 },
    };

    int dst_x = 526;
    for (const GlyphBox& g : kGlyphs) {
        int gw = g.x1 - g.x0 + 1;
        if (g.ch == 'i') {
            for (int dy = 0; dy < 15; ++dy) {
                if ((dy >= 0 && dy <= 8) || (dy >= 11 && dy <= 12)) {
                    int dry = matched_flip ? (511 - (144 + dy)) : (144 + dy);
                    for (int dx = 0; dx < gw; ++dx) {
                        write_px(dst, dry, dst_x + dx, white_val);
                    }
                }
            }
        } else {
            for (int dy = 0; dy < 15; ++dy) {
                int sry = matched_flip ? (511 - (g.y0 + dy)) : (g.y0 + dy);
                int dry = matched_flip ? (511 - (144 + dy)) : (144 + dy);
                for (int dx = 0; dx < gw; ++dx) {
                    if (read_px(src, sry, g.x0 + dx) != 0) {
                        write_px(dst, dry, dst_x + dx, white_val);
                    }
                }
            }
        }
        dst_x += gw + 3;
    }

    fprintf(stderr, "[GL] Patched boot WARNING screen branding: SEGA CORPORATION -> EVILCORP.Ai (flip=%d, bpp=%d)\n",
            matched_flip, bpp);
    return true;
}

} // namespace

void gl_shim_set_headless(int headless) {
    g_headless = headless;
}

void gl_shim_set_debug(int enabled) {
    g_gl_debug = enabled;
}

void gl_shim_set_bloom(float strength) {
    g_bloom_strength = std::clamp(strength, 0.0f, 1.0f);
}

void gl_shim_set_aspect_mode(int mode) {
    g_aspect_mode = (mode >= 0 && mode <= 2) ? mode : 0;
}

void gl_shim_configure(int width, int height, int fullscreen, int vsync,
                       int max_frames, int capture_frame, const char* capture_path) {
    if (width > 0) g_cfg_w = width;
    if (height > 0) g_cfg_h = height;
    g_cfg_fullscreen = fullscreen;
    g_cfg_vsync = vsync;
    g_max_frames = max_frames;
    g_capture_frame = capture_frame;
    if (capture_path && capture_path[0]) {
        strncpy(g_capture_path, capture_path, sizeof(g_capture_path) - 1);
        g_capture_path[sizeof(g_capture_path) - 1] = '\0';
    } else {
        g_capture_path[0] = '\0';
    }
}

void gl_shim_add_capture_frame(int frame, const char* path) {
    if (frame <= 0 || !path || !path[0] || g_extra_capture_count >= 8) return;
    CapturePoint& cp = g_extra_captures[g_extra_capture_count++];
    cp.frame = frame;
    snprintf(cp.path, sizeof(cp.path), "%s", path);
}

uint64_t gl_shim_get_frame_count(void) {
    return g_frame_count;
}

void gl_shim_pump_messages(void) {
    if (g_headless || !g_hwnd) return;
    MSG msg;
    while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
        if (msg.message == WM_QUIT) {
            g_close_requested = true;
        }
    }
}

void gl_shim_shutdown(void) {
    if (g_hglrc) {
        wglMakeCurrent(nullptr, nullptr);
        wglDeleteContext(g_hglrc);
        g_hglrc = nullptr;
    }
    if (g_hwnd && g_hdc) {
        ReleaseDC(g_hwnd, g_hdc);
        g_hdc = nullptr;
    }
    if (g_hwnd) {
        DestroyWindow(g_hwnd);
        g_hwnd = nullptr;
    }
    if (g_timer_period_active) {
        timeEndPeriod(1);
        g_timer_period_active = false;
    }
}

int recomp_try_gl_plt(RecompContext* ctx, const char* sym) {
    if (strncmp(sym, "gl", 2) != 0) {
        return 0;
    }

    /* --- GLUT --- */
    if (strcmp(sym, "glutInit") == 0 || strcmp(sym, "glutInitDisplayMode") == 0 ||
        strcmp(sym, "glutGameModeString") == 0 || strcmp(sym, "glutSetCursor") == 0 ||
        strcmp(sym, "glutInitWindowPosition") == 0) {
        ctx->esp += 4u;
        return 1;
    }
    if (strcmp(sym, "glutInitWindowSize") == 0) {
        /* Respect user resolution config if explicitly set, otherwise accept game defaults */
        if (g_cfg_w <= 0) g_cfg_w = arg_i32(ctx, 0) > 0 ? arg_i32(ctx, 0) : 1280;
        if (g_cfg_h <= 0) g_cfg_h = arg_i32(ctx, 1) > 0 ? arg_i32(ctx, 1) : 768;
        ctx->esp += 4u;
        return 1;
    }
    if (strcmp(sym, "glutEnterGameMode") == 0) {
        ensure_gl_window();
        ctx->eax = 1u;
        ctx->esp += 4u;
        return 1;
    }
    if (strcmp(sym, "glutKeyboardFunc") == 0) {
        g_glut_kbd_cb = arg_u32(ctx, 0);
        ctx->esp += 4u;
        return 1;
    }
    if (strcmp(sym, "glutSpecialFunc") == 0) {
        g_glut_special_cb = arg_u32(ctx, 0);
        ctx->esp += 4u;
        return 1;
    }
    if (strcmp(sym, "glutSwapBuffers") == 0) {
        g_frame_count++;
        if (!g_headless && g_hdc) {
            sync_client_rect_from_hwnd(g_hwnd, true);
            if (g_capture_frame > 0 && (int)g_frame_count == g_capture_frame && g_capture_path[0]) {
                glFinish();
                write_bmp_file(g_capture_path, g_client_w, g_client_h);
            }
            for (int ci = 0; ci < g_extra_capture_count; ++ci) {
                if ((int)g_frame_count == g_extra_captures[ci].frame && g_extra_captures[ci].path[0]) {
                    glFinish();
                    write_bmp_file(g_extra_captures[ci].path, g_client_w, g_client_h);
                }
            }
            SwapBuffers(g_hdc);
            if (g_cfg_vsync && g_qpc_freq.QuadPart > 0) {
                const int64_t frame_ticks = (g_qpc_freq.QuadPart + 30) / 60;
                LARGE_INTEGER now;
                QueryPerformanceCounter(&now);
                if (g_next_frame_qpc.QuadPart == 0 || now.QuadPart - g_next_frame_qpc.QuadPart > frame_ticks * 4) {
                    g_next_frame_qpc.QuadPart = now.QuadPart + frame_ticks;
                } else {
                    while (now.QuadPart < g_next_frame_qpc.QuadPart) {
                        int64_t rem_ms = (g_next_frame_qpc.QuadPart - now.QuadPart) * 1000 / g_qpc_freq.QuadPart;
                        if (rem_ms > 2) {
                            Sleep((DWORD)(rem_ms - 1));
                        } else {
                            YieldProcessor();
                        }
                        QueryPerformanceCounter(&now);
                    }
                    g_next_frame_qpc.QuadPart += frame_ticks;
                }
            }

            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            double dt = (double)(now.QuadPart - g_fps_last_qpc.QuadPart) / (double)g_qpc_freq.QuadPart;
            if (dt >= 0.5) {
                double fps = (double)(g_frame_count - g_fps_last_frame) / dt;
                char pad_label[64];
                input_get_gamepad_label(pad_label, sizeof(pad_label));
                char title[256];
                snprintf(title, sizeof(title),
                         "OutRun 2 SP SDX - Native Win64 Recomp | %.1f FPS | %dx%d | [%s] | F11=Fullscreen",
                         fps, g_client_w, g_client_h, pad_label);
                SetWindowTextA(g_hwnd, title);
                g_fps_last_qpc = now;
                g_fps_last_frame = g_frame_count;
            }
        }
        gl_shim_pump_messages();
        input_poll(g_hwnd);
        if (g_close_requested || (g_max_frames > 0 && (int)g_frame_count >= g_max_frames)) {
            ctx->stop_requested = 1;
            MEM_W32(ctx, 0x08264464u, 1u);
            RaiseException(0xE0524501u, 0, 0, nullptr);
        }
        ctx->esp += 4u;
        return 1;
    }
    if (strcmp(sym, "glutMainLoopEvent") == 0) {
        gl_shim_pump_messages();
        input_poll(g_hwnd);
        if (g_close_requested) {
            ctx->stop_requested = 1;
            MEM_W32(ctx, 0x08264464u, 1u);
            RaiseException(0xE0524501u, 0, 0, nullptr);
        }
        ctx->esp += 4u;
        return 1;
    }
    if (strcmp(sym, "glutBitmapCharacter") == 0 || strcmp(sym, "glutSolidTeapot") == 0) {
        ctx->esp += 4u;
        return 1;
    }

    /* Headless smoke mode: track program IDs so shader loading succeeds cleanly */
    if (g_headless) {
        if (strcmp(sym, "glGetError") == 0) {
            ctx->eax = 0;
        } else if (strcmp(sym, "glIsEnabled") == 0) {
            ctx->eax = 0;
        } else if (strcmp(sym, "glIsProgramARB") == 0 || strcmp(sym, "glIsProgramNV") == 0) {
            uint32_t id = arg_u32(ctx, 0);
            ctx->eax = g_headless_programs.count(id) ? 1u : 0u;
        } else if (strcmp(sym, "glGetProgramivARB") == 0) {
            GLenum pname = (GLenum)arg_u32(ctx, 1);
            GLint* out = (GLint*)arg_ptr(ctx, 2);
            if (out) *out = (pname == GL_PROGRAM_UNDER_NATIVE_LIMITS_ARB) ? 1 : 0;
        } else if (strcmp(sym, "gluErrorString") == 0) {
            ctx->eax = guest_alloc_cstr("no error");
        } else if (strcmp(sym, "glGenProgramsARB") == 0 || strcmp(sym, "glGenProgramsNV") == 0) {
            GLsizei n = arg_i32(ctx, 0);
            uint32_t out_va = arg_u32(ctx, 1);
            for (GLsizei i = 0; i < n; ++i) {
                uint32_t id = g_next_prog_id++;
                g_headless_programs.insert(id);
                MEM_W32(ctx, out_va + (uint32_t)i * 4u, id);
            }
        } else if (strcmp(sym, "glGenTextures") == 0 || strcmp(sym, "glGenBuffers") == 0 ||
                   strcmp(sym, "glGenFramebuffersEXT") == 0 || strcmp(sym, "glGenOcclusionQueriesNV") == 0) {
            GLsizei n = arg_i32(ctx, 0);
            uint32_t out_va = arg_u32(ctx, 1);
            for (GLsizei i = 0; i < n; ++i) {
                MEM_W32(ctx, out_va + (uint32_t)i * 4u, g_next_prog_id++);
            }
        }
        ctx->esp += 4u;
        return 1;
    }

    ensure_gl_window();

    /* --- GLU --- */
    if (strcmp(sym, "gluErrorString") == 0) {
        const GLubyte* s = gluErrorString((GLenum)arg_u32(ctx, 0));
        ctx->eax = guest_alloc_cstr(s ? (const char*)s : "gl error");
    } else if (strcmp(sym, "gluOrtho2D") == 0) {
        gluOrtho2D(arg_f64(ctx, 0), arg_f64(ctx, 8), arg_f64(ctx, 16), arg_f64(ctx, 24));
    } else if (strcmp(sym, "gluPerspective") == 0) {
        gluPerspective(arg_f64(ctx, 0), arg_f64(ctx, 8), arg_f64(ctx, 16), arg_f64(ctx, 24));
    } else if (strcmp(sym, "gluLookAt") == 0) {
        gluLookAt(arg_f64(ctx, 0), arg_f64(ctx, 8), arg_f64(ctx, 16),
                  arg_f64(ctx, 24), arg_f64(ctx, 32), arg_f64(ctx, 40),
                  arg_f64(ctx, 48), arg_f64(ctx, 56), arg_f64(ctx, 64));
    }
    /* --- Core GL 1.1 --- */
    else if (strcmp(sym, "glEnable") == 0) {
        GLenum cap = (GLenum)arg_u32(ctx, 0);
        if (cap == 0x8870u) cap = 0x8804u;
        glEnable(cap);
    }
    else if (strcmp(sym, "glDisable") == 0) {
        GLenum cap = (GLenum)arg_u32(ctx, 0);
        if (cap == 0x8870u) cap = 0x8804u;
        glDisable(cap);
    }
    else if (strcmp(sym, "glIsEnabled") == 0) {
        GLenum cap = (GLenum)arg_u32(ctx, 0);
        if (cap == 0x8870u) cap = 0x8804u;
        ctx->eax = (uint32_t)glIsEnabled(cap);
    }
    else if (strcmp(sym, "glGetError") == 0) ctx->eax = (uint32_t)glGetError();
    else if (strcmp(sym, "glGetIntegerv") == 0) {
        GLenum pname = (GLenum)arg_u32(ctx, 0);
        GLint* out = (GLint*)arg_ptr(ctx, 1);
        if (pname == GL_VIEWPORT && out) {
            memcpy(out, g_logical_viewport, sizeof(g_logical_viewport));
        } else {
            glGetIntegerv(pname, out);
        }
    }
    else if (strcmp(sym, "glGetFloatv") == 0) glGetFloatv((GLenum)arg_u32(ctx, 0), (GLfloat*)arg_ptr(ctx, 1));
    else if (strcmp(sym, "glClear") == 0) glClear((GLbitfield)arg_u32(ctx, 0));
    else if (strcmp(sym, "glClearColor") == 0) {
        g_guest_clear_color[0] = arg_f32(ctx, 0);
        g_guest_clear_color[1] = arg_f32(ctx, 1);
        g_guest_clear_color[2] = arg_f32(ctx, 2);
        g_guest_clear_color[3] = arg_f32(ctx, 3);
        glClearColor(g_guest_clear_color[0], g_guest_clear_color[1], g_guest_clear_color[2], g_guest_clear_color[3]);
    }
    else if (strcmp(sym, "glColorMask") == 0) glColorMask((GLboolean)arg_u32(ctx, 0), (GLboolean)arg_u32(ctx, 1), (GLboolean)arg_u32(ctx, 2), (GLboolean)arg_u32(ctx, 3));
    else if (strcmp(sym, "glDepthFunc") == 0) glDepthFunc((GLenum)arg_u32(ctx, 0));
    else if (strcmp(sym, "glDepthMask") == 0) glDepthMask((GLboolean)arg_u32(ctx, 0));
    else if (strcmp(sym, "glAlphaFunc") == 0) glAlphaFunc((GLenum)arg_u32(ctx, 0), arg_f32(ctx, 1));
    else if (strcmp(sym, "glBlendFunc") == 0) glBlendFunc((GLenum)arg_u32(ctx, 0), (GLenum)arg_u32(ctx, 1));
    else if (strcmp(sym, "glCullFace") == 0) glCullFace((GLenum)arg_u32(ctx, 0));
    else if (strcmp(sym, "glFrontFace") == 0) glFrontFace((GLenum)arg_u32(ctx, 0));
    else if (strcmp(sym, "glViewport") == 0) {
        g_logical_viewport[0] = arg_i32(ctx, 0);
        g_logical_viewport[1] = arg_i32(ctx, 1);
        g_logical_viewport[2] = arg_i32(ctx, 2);
        g_logical_viewport[3] = arg_i32(ctx, 3);
        apply_active_viewport();
    }
    else if (strcmp(sym, "glScissor") == 0) {
        g_logical_scissor[0] = arg_i32(ctx, 0);
        g_logical_scissor[1] = arg_i32(ctx, 1);
        g_logical_scissor[2] = arg_i32(ctx, 2);
        g_logical_scissor[3] = arg_i32(ctx, 3);
        apply_active_scissor();
    }
    else if (strcmp(sym, "glMatrixMode") == 0) glMatrixMode((GLenum)arg_u32(ctx, 0));
    else if (strcmp(sym, "glLoadIdentity") == 0) glLoadIdentity();
    else if (strcmp(sym, "glPushMatrix") == 0) glPushMatrix();
    else if (strcmp(sym, "glPopMatrix") == 0) glPopMatrix();
    else if (strcmp(sym, "glLoadMatrixf") == 0) glLoadMatrixf((const GLfloat*)arg_ptr(ctx, 0));
    else if (strcmp(sym, "glMultMatrixf") == 0) glMultMatrixf((const GLfloat*)arg_ptr(ctx, 0));
    else if (strcmp(sym, "glRotatef") == 0) glRotatef(arg_f32(ctx, 0), arg_f32(ctx, 1), arg_f32(ctx, 2), arg_f32(ctx, 3));
    else if (strcmp(sym, "glOrtho") == 0) glOrtho(arg_f64(ctx, 0), arg_f64(ctx, 8), arg_f64(ctx, 16), arg_f64(ctx, 24), arg_f64(ctx, 32), arg_f64(ctx, 40));
    else if (strcmp(sym, "glBegin") == 0) { g_in_begin_end = true; glBegin((GLenum)arg_u32(ctx, 0)); }
    else if (strcmp(sym, "glEnd") == 0) { glEnd(); g_in_begin_end = false; }
    else if (strcmp(sym, "glVertex3f") == 0) glVertex3f(arg_f32(ctx, 0), arg_f32(ctx, 1), arg_f32(ctx, 2));
    else if (strcmp(sym, "glVertex4f") == 0) glVertex4f(arg_f32(ctx, 0), arg_f32(ctx, 1), arg_f32(ctx, 2), arg_f32(ctx, 3));
    else if (strcmp(sym, "glNormal3f") == 0) glNormal3f(arg_f32(ctx, 0), arg_f32(ctx, 1), arg_f32(ctx, 2));
    else if (strcmp(sym, "glColor3ub") == 0) glColor3ub((GLubyte)arg_u32(ctx, 0), (GLubyte)arg_u32(ctx, 1), (GLubyte)arg_u32(ctx, 2));
    else if (strcmp(sym, "glColor4ub") == 0) glColor4ub((GLubyte)arg_u32(ctx, 0), (GLubyte)arg_u32(ctx, 1), (GLubyte)arg_u32(ctx, 2), (GLubyte)arg_u32(ctx, 3));
    else if (strcmp(sym, "glTexCoord2f") == 0) glTexCoord2f(arg_f32(ctx, 0), arg_f32(ctx, 1));
    else if (strcmp(sym, "glTexCoord4f") == 0) glTexCoord4f(arg_f32(ctx, 0), arg_f32(ctx, 1), arg_f32(ctx, 2), arg_f32(ctx, 3));
    else if (strcmp(sym, "glRecti") == 0) glRecti(arg_i32(ctx, 0), arg_i32(ctx, 1), arg_i32(ctx, 2), arg_i32(ctx, 3));
    else if (strcmp(sym, "glRasterPos3f") == 0) glRasterPos3f(arg_f32(ctx, 0), arg_f32(ctx, 1), arg_f32(ctx, 2));
    else if (strcmp(sym, "glFlush") == 0) glFlush();
    else if (strcmp(sym, "glFinish") == 0) glFinish();
    else if (strcmp(sym, "glHint") == 0) glHint((GLenum)arg_u32(ctx, 0), (GLenum)arg_u32(ctx, 1));
    else if (strcmp(sym, "glShadeModel") == 0) glShadeModel((GLenum)arg_u32(ctx, 0));
    else if (strcmp(sym, "glPolygonOffset") == 0) glPolygonOffset(arg_f32(ctx, 0), arg_f32(ctx, 1));
    else if (strcmp(sym, "glPointSize") == 0) glPointSize(arg_f32(ctx, 0));
    else if (strcmp(sym, "glPushAttrib") == 0) {
        GLbitfield mask = (GLbitfield)arg_u32(ctx, 0);
        if (g_attrib_sp < 32) {
            g_attrib_stack[g_attrib_sp].mask = mask;
            memcpy(g_attrib_stack[g_attrib_sp].viewport, g_logical_viewport, sizeof(g_logical_viewport));
            memcpy(g_attrib_stack[g_attrib_sp].scissor, g_logical_scissor, sizeof(g_logical_scissor));
            g_attrib_sp++;
        }
        glPushAttrib(mask);
    }
    else if (strcmp(sym, "glPopAttrib") == 0) {
        glPopAttrib();
        if (g_attrib_sp > 0) {
            --g_attrib_sp;
            if (g_attrib_stack[g_attrib_sp].mask & 0x00000800u /* GL_VIEWPORT_BIT */) {
                memcpy(g_logical_viewport, g_attrib_stack[g_attrib_sp].viewport, sizeof(g_logical_viewport));
            }
            if (g_attrib_stack[g_attrib_sp].mask & 0x00080000u /* GL_SCISSOR_BIT */) {
                memcpy(g_logical_scissor, g_attrib_stack[g_attrib_sp].scissor, sizeof(g_logical_scissor));
                apply_active_scissor();
            }
        }
        apply_active_viewport();
    }
    else if (strcmp(sym, "glPushClientAttrib") == 0) glPushClientAttrib((GLbitfield)arg_u32(ctx, 0));
    else if (strcmp(sym, "glPopClientAttrib") == 0) glPopClientAttrib();
    else if (strcmp(sym, "glEnableClientState") == 0) glEnableClientState((GLenum)arg_u32(ctx, 0));
    else if (strcmp(sym, "glDisableClientState") == 0) glDisableClientState((GLenum)arg_u32(ctx, 0));
    else if (strcmp(sym, "glVertexPointer") == 0) glVertexPointer(arg_i32(ctx, 0), (GLenum)arg_u32(ctx, 1), arg_i32(ctx, 2), arg_vbo_ptr(ctx, 3));
    else if (strcmp(sym, "glNormalPointer") == 0) glNormalPointer((GLenum)arg_u32(ctx, 0), arg_i32(ctx, 1), arg_vbo_ptr(ctx, 2));
    else if (strcmp(sym, "glColorPointer") == 0) glColorPointer(arg_i32(ctx, 0), (GLenum)arg_u32(ctx, 1), arg_i32(ctx, 2), arg_vbo_ptr(ctx, 3));
    else if (strcmp(sym, "glTexCoordPointer") == 0) glTexCoordPointer(arg_i32(ctx, 0), (GLenum)arg_u32(ctx, 1), arg_i32(ctx, 2), arg_vbo_ptr(ctx, 3));
    else if (strcmp(sym, "glDrawArrays") == 0) glDrawArrays((GLenum)arg_u32(ctx, 0), arg_i32(ctx, 1), arg_i32(ctx, 2));
    else if (strcmp(sym, "glDrawElements") == 0) glDrawElements((GLenum)arg_u32(ctx, 0), arg_i32(ctx, 1), (GLenum)arg_u32(ctx, 2), arg_ibo_ptr(ctx, 3));
    else if (strcmp(sym, "glGenTextures") == 0) glGenTextures(arg_i32(ctx, 0), (GLuint*)arg_ptr(ctx, 1));
    else if (strcmp(sym, "glDeleteTextures") == 0) glDeleteTextures(arg_i32(ctx, 0), (const GLuint*)arg_ptr(ctx, 1));
    else if (strcmp(sym, "glBindTexture") == 0) {
        GLenum target = (GLenum)arg_u32(ctx, 0);
        GLuint tex = arg_u32(ctx, 1);
        if (target == GL_TEXTURE_2D) g_bound_tex_2d = tex;
        glBindTexture(target, tex);
    }
    else if (strcmp(sym, "glTexParameteri") == 0) {
        GLenum target = (GLenum)arg_u32(ctx, 0);
        GLenum pname  = (GLenum)arg_u32(ctx, 1);
        GLint  param  = arg_i32(ctx, 2);
        /* Use bilinear filtering when DrawDefaultRenderTarget scales 1280x768 DefaultColorBuffer to a resized/fullscreen FBO 0 */
        if (g_bound_fbo == 0u && target == GL_TEXTURE_2D && param == GL_NEAREST &&
            (pname == GL_TEXTURE_MAG_FILTER || pname == GL_TEXTURE_MIN_FILTER) &&
            (g_client_w != 1280 || g_client_h != 768) &&
            g_bound_tex_2d != 0u && g_bound_tex_2d == MEM_R32(ctx, 0x08346364u)) {
            param = GL_LINEAR;
        }
        glTexParameteri(target, pname, param);
    }
    else if (strcmp(sym, "glTexParameterf") == 0) glTexParameterf((GLenum)arg_u32(ctx, 0), (GLenum)arg_u32(ctx, 1), arg_f32(ctx, 2));
    else if (strcmp(sym, "glTexParameterfv") == 0) glTexParameterfv((GLenum)arg_u32(ctx, 0), (GLenum)arg_u32(ctx, 1), (const GLfloat*)arg_ptr(ctx, 2));
    else if (strcmp(sym, "glTexEnvi") == 0) glTexEnvi((GLenum)arg_u32(ctx, 0), (GLenum)arg_u32(ctx, 1), arg_i32(ctx, 2));
    else if (strcmp(sym, "glTexEnvf") == 0) glTexEnvf((GLenum)arg_u32(ctx, 0), (GLenum)arg_u32(ctx, 1), arg_f32(ctx, 2));
    else if (strcmp(sym, "glTexImage2D") == 0) {
        GLenum target = (GLenum)arg_u32(ctx, 0);
        GLint level = arg_i32(ctx, 1);
        GLint internalfmt = arg_i32(ctx, 2);
        GLsizei w = arg_i32(ctx, 3);
        GLsizei h = arg_i32(ctx, 4);
        GLint border = arg_i32(ctx, 5);
        GLenum format = (GLenum)arg_u32(ctx, 6);
        GLenum type = (GLenum)arg_u32(ctx, 7);
        const void* pixels = arg_ptr(ctx, 8);
        std::vector<uint8_t> patched;
        if (patch_warning_texture_if_needed(target, level, w, h, format, type, pixels, patched)) {
            pixels = patched.data();
        }
        glTexImage2D(target, level, internalfmt, w, h, border, format, type, pixels);
    }
    else if (strcmp(sym, "glTexSubImage2D") == 0) glTexSubImage2D((GLenum)arg_u32(ctx, 0), arg_i32(ctx, 1), arg_i32(ctx, 2), arg_i32(ctx, 3), arg_i32(ctx, 4), arg_i32(ctx, 5), (GLenum)arg_u32(ctx, 6), (GLenum)arg_u32(ctx, 7), arg_ptr(ctx, 8));
    else if (strcmp(sym, "glPixelStorei") == 0) glPixelStorei((GLenum)arg_u32(ctx, 0), arg_i32(ctx, 1));
    else if (strcmp(sym, "glReadPixels") == 0) glReadPixels(arg_i32(ctx, 0), arg_i32(ctx, 1), arg_i32(ctx, 2), arg_i32(ctx, 3), (GLenum)arg_u32(ctx, 4), (GLenum)arg_u32(ctx, 5), arg_ptr(ctx, 6));
    else if (strcmp(sym, "glFogf") == 0) glFogf((GLenum)arg_u32(ctx, 0), arg_f32(ctx, 1));
    else if (strcmp(sym, "glFogfv") == 0) glFogfv((GLenum)arg_u32(ctx, 0), (const GLfloat*)arg_ptr(ctx, 1));
    else if (strcmp(sym, "glFogi") == 0) glFogi((GLenum)arg_u32(ctx, 0), arg_i32(ctx, 1));
    else if (strcmp(sym, "glLightModeli") == 0) glLightModeli((GLenum)arg_u32(ctx, 0), arg_i32(ctx, 1));
    else if (strcmp(sym, "glLightfv") == 0) glLightfv((GLenum)arg_u32(ctx, 0), (GLenum)arg_u32(ctx, 1), (const GLfloat*)arg_ptr(ctx, 2));
    else if (strcmp(sym, "glMaterialf") == 0) glMaterialf((GLenum)arg_u32(ctx, 0), (GLenum)arg_u32(ctx, 1), arg_f32(ctx, 2));
    else if (strcmp(sym, "glMaterialfv") == 0) glMaterialfv((GLenum)arg_u32(ctx, 0), (GLenum)arg_u32(ctx, 1), (const GLfloat*)arg_ptr(ctx, 2));
    else if (strcmp(sym, "glColorMaterial") == 0) glColorMaterial((GLenum)arg_u32(ctx, 0), (GLenum)arg_u32(ctx, 1));
    else if (strcmp(sym, "glStencilFunc") == 0) glStencilFunc((GLenum)arg_u32(ctx, 0), arg_i32(ctx, 1), arg_u32(ctx, 2));
    else if (strcmp(sym, "glStencilMask") == 0) glStencilMask(arg_u32(ctx, 0));
    else if (strcmp(sym, "glStencilOp") == 0) glStencilOp((GLenum)arg_u32(ctx, 0), (GLenum)arg_u32(ctx, 1), (GLenum)arg_u32(ctx, 2));
    /* --- Core Extensions / VBO / FBO --- */
    else if (strcmp(sym, "glActiveTexture") == 0 || strcmp(sym, "glActiveTextureARB") == 0) {
        if (p_glActiveTexture) p_glActiveTexture((GLenum)arg_u32(ctx, 0));
    } else if (strcmp(sym, "glClientActiveTexture") == 0 || strcmp(sym, "glClientActiveTextureARB") == 0) {
        if (p_glClientActiveTexture) p_glClientActiveTexture((GLenum)arg_u32(ctx, 0));
    } else if (strcmp(sym, "glBlendColor") == 0) {
        if (p_glBlendColor) p_glBlendColor(arg_f32(ctx, 0), arg_f32(ctx, 1), arg_f32(ctx, 2), arg_f32(ctx, 3));
    } else if (strcmp(sym, "glBlendEquation") == 0) {
        if (p_glBlendEquation) p_glBlendEquation((GLenum)arg_u32(ctx, 0));
    } else if (strcmp(sym, "glGenBuffers") == 0) {
        if (p_glGenBuffers) p_glGenBuffers(arg_i32(ctx, 0), (GLuint*)arg_ptr(ctx, 1));
    } else if (strcmp(sym, "glDeleteBuffers") == 0) {
        if (p_glDeleteBuffers) p_glDeleteBuffers(arg_i32(ctx, 0), (const GLuint*)arg_ptr(ctx, 1));
    } else if (strcmp(sym, "glBindBuffer") == 0) {
        GLenum target = (GLenum)arg_u32(ctx, 0);
        GLuint id = arg_u32(ctx, 1);
        if (target == GL_ARRAY_BUFFER) g_bound_array_buffer = id;
        else if (target == GL_ELEMENT_ARRAY_BUFFER) g_bound_element_buffer = id;
        if (p_glBindBuffer) p_glBindBuffer(target, id);
    } else if (strcmp(sym, "glBufferData") == 0) {
        if (p_glBufferData) p_glBufferData((GLenum)arg_u32(ctx, 0), (ptrdiff_t)arg_i32(ctx, 1), arg_ptr(ctx, 2), (GLenum)arg_u32(ctx, 3));
    } else if (strcmp(sym, "glGenFramebuffersEXT") == 0) {
        if (p_glGenFramebuffers) p_glGenFramebuffers(arg_i32(ctx, 0), (GLuint*)arg_ptr(ctx, 1));
    } else if (strcmp(sym, "glDeleteFramebuffersEXT") == 0) {
        if (p_glDeleteFramebuffers) p_glDeleteFramebuffers(arg_i32(ctx, 0), (const GLuint*)arg_ptr(ctx, 1));
    } else if (strcmp(sym, "glBindFramebufferEXT") == 0) {
        g_bound_fbo = arg_u32(ctx, 1);
        if (p_glBindFramebuffer) p_glBindFramebuffer((GLenum)arg_u32(ctx, 0), g_bound_fbo);
        if (g_bound_fbo == 0u && g_hglrc && !g_in_begin_end) {
            int bx = 0, by = 0, bw = g_client_w, bh = g_client_h;
            compute_fbo0_box(&bx, &by, &bw, &bh);
            if (bx > 0 || by > 0 || bw < g_client_w || bh < g_client_h) {
                GLboolean was_scissor = glIsEnabled(GL_SCISSOR_TEST);
                if (was_scissor) glDisable(GL_SCISSOR_TEST);
                glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT);
                glClearColor(g_guest_clear_color[0], g_guest_clear_color[1], g_guest_clear_color[2], g_guest_clear_color[3]);
                if (was_scissor) glEnable(GL_SCISSOR_TEST);
            }
        }
        apply_active_viewport();
    } else if (strcmp(sym, "glFramebufferTexture2DEXT") == 0) {
        if (p_glFramebufferTexture2D) p_glFramebufferTexture2D((GLenum)arg_u32(ctx, 0), (GLenum)arg_u32(ctx, 1), (GLenum)arg_u32(ctx, 2), arg_u32(ctx, 3), arg_i32(ctx, 4));
    } else if (strcmp(sym, "glCompressedTexImage2DARB") == 0) {
        if (p_glCompressedTexImage2D) p_glCompressedTexImage2D((GLenum)arg_u32(ctx, 0), arg_i32(ctx, 1), (GLenum)arg_u32(ctx, 2), arg_i32(ctx, 3), arg_i32(ctx, 4), arg_i32(ctx, 5), arg_i32(ctx, 6), arg_ptr(ctx, 7));
    } else if (strcmp(sym, "glVertexAttribPointerARB") == 0) {
        if (p_glVertexAttribPointer) p_glVertexAttribPointer(arg_u32(ctx, 0), arg_i32(ctx, 1), (GLenum)arg_u32(ctx, 2), (GLboolean)arg_u32(ctx, 3), arg_i32(ctx, 4), arg_vbo_ptr(ctx, 5));
    } else if (strcmp(sym, "glEnableVertexAttribArrayARB") == 0) {
        if (p_glEnableVertexAttribArray) p_glEnableVertexAttribArray(arg_u32(ctx, 0));
    } else if (strcmp(sym, "glDisableVertexAttribArrayARB") == 0) {
        if (p_glDisableVertexAttribArray) p_glDisableVertexAttribArray(arg_u32(ctx, 0));
    } else if (strcmp(sym, "glPointParameterf") == 0) {
        if (p_glPointParameterf) p_glPointParameterf((GLenum)arg_u32(ctx, 0), arg_f32(ctx, 1));
    } else if (strcmp(sym, "glPointParameterfv") == 0) {
        if (p_glPointParameterfv) p_glPointParameterfv((GLenum)arg_u32(ctx, 0), (const GLfloat*)arg_ptr(ctx, 1));
    } else if (strcmp(sym, "glSecondaryColor3ub") == 0) {
        if (p_glSecondaryColor3ub) p_glSecondaryColor3ub((GLubyte)arg_u32(ctx, 0), (GLubyte)arg_u32(ctx, 1), (GLubyte)arg_u32(ctx, 2));
    }
    /* --- Hardware ARB / NV Vertex & Fragment Shaders --- */
    else if (strcmp(sym, "glGenProgramsARB") == 0) {
        if (p_glGenProgramsARB) p_glGenProgramsARB(arg_i32(ctx, 0), (GLuint*)arg_ptr(ctx, 1));
    } else if (strcmp(sym, "glBindProgramARB") == 0) {
        if (p_glBindProgramARB) p_glBindProgramARB((GLenum)arg_u32(ctx, 0), arg_u32(ctx, 1));
    } else if (strcmp(sym, "glIsProgramARB") == 0) {
        ctx->eax = p_glIsProgramARB ? (uint32_t)p_glIsProgramARB(arg_u32(ctx, 0)) : 0u;
    } else if (strcmp(sym, "glProgramStringARB") == 0) {
        GLenum target = (GLenum)arg_u32(ctx, 0);
        GLenum fmt = (GLenum)arg_u32(ctx, 1);
        GLsizei len = arg_i32(ctx, 2);
        const char* str = (const char*)arg_ptr(ctx, 3);
        if (p_glProgramStringARB && str && len > 0) {
            if (target == 0x8804u && len >= 5 && strncmp(str, "!!FP2", 5) == 0) {
                std::string arb = translate_fp2_to_arbfp(str, len);
                p_glProgramStringARB(0x8804u, 0x8875u, (GLsizei)arb.size(), arb.c_str());
            } else if (target == 0x8804u && len >= 10 && strncmp(str, "!!ARBfp1.0", 10) == 0) {
                std::string patched = patch_arbfp_for_modern_nvidia(str, len);
                p_glProgramStringARB(target, fmt, (GLsizei)patched.size(), patched.c_str());
                GLint err_pos = -1;
                glGetIntegerv(0x864Bu, &err_pos); /* GL_PROGRAM_ERROR_POSITION_ARB */
                if (err_pos >= 0) {
                    const GLubyte* err_str = glGetString(0x8874u); /* GL_PROGRAM_ERROR_STRING_ARB */
                    fprintf(stderr, "[GL-SHADER-ERR] Patched ARBfp1.0 compile error at %d: %s\n",
                            (int)err_pos, err_str ? (const char*)err_str : "unknown");
                    p_glProgramStringARB(target, fmt, len, str);
                }
            } else {
                p_glProgramStringARB(target, fmt, len, str);
            }
        }
    } else if (strcmp(sym, "glProgramLocalParameter4fARB") == 0) {
        if (p_glProgramLocalParameter4fARB) p_glProgramLocalParameter4fARB((GLenum)arg_u32(ctx, 0), arg_u32(ctx, 1), arg_f32(ctx, 2), arg_f32(ctx, 3), arg_f32(ctx, 4), arg_f32(ctx, 5));
    } else if (strcmp(sym, "glProgramLocalParameter4fvARB") == 0) {
        if (p_glProgramLocalParameter4fvARB) p_glProgramLocalParameter4fvARB((GLenum)arg_u32(ctx, 0), arg_u32(ctx, 1), (const GLfloat*)arg_ptr(ctx, 2));
    } else if (strcmp(sym, "glGetProgramivARB") == 0) {
        if (p_glGetProgramivARB) p_glGetProgramivARB((GLenum)arg_u32(ctx, 0), (GLenum)arg_u32(ctx, 1), (GLint*)arg_ptr(ctx, 2));
    } else if (strcmp(sym, "glGenProgramsNV") == 0) {
        if (p_glGenProgramsNV) p_glGenProgramsNV(arg_i32(ctx, 0), (GLuint*)arg_ptr(ctx, 1));
    } else if (strcmp(sym, "glDeleteProgramsNV") == 0) {
        if (p_glDeleteProgramsNV) p_glDeleteProgramsNV(arg_i32(ctx, 0), (const GLuint*)arg_ptr(ctx, 1));
    } else if (strcmp(sym, "glBindProgramNV") == 0) {
        GLenum target = (GLenum)arg_u32(ctx, 0);
        GLuint id = arg_u32(ctx, 1);
        if (target == 0x8870u) {
            if (p_glBindProgramARB) p_glBindProgramARB(0x8804u, id);
        } else if (p_glBindProgramNV) {
            p_glBindProgramNV(target, id);
        }
    } else if (strcmp(sym, "glIsProgramNV") == 0) {
        ctx->eax = p_glIsProgramNV ? (uint32_t)p_glIsProgramNV(arg_u32(ctx, 0)) : 0u;
    } else if (strcmp(sym, "glLoadProgramNV") == 0) {
        GLenum target = (GLenum)arg_u32(ctx, 0);
        GLuint id = arg_u32(ctx, 1);
        GLsizei len = arg_i32(ctx, 2);
        const GLubyte* str = (const GLubyte*)arg_ptr(ctx, 3);
        if (p_glLoadProgramNV && str && len > 0) {
            if (target == 0x8620u && len >= 7 && strncmp((const char*)str, "!!VP2.0", 7) == 0) {
                std::string patched = patch_vp2_for_modern_nvidia((const char*)str, len);
                p_glLoadProgramNV(target, id, (GLsizei)patched.size(), (const GLubyte*)patched.c_str());
                GLint err_pos = -1;
                glGetIntegerv(0x864Bu, &err_pos); /* GL_PROGRAM_ERROR_POSITION_NV */
                if (err_pos >= 0) {
                    const GLubyte* err_str = glGetString(0x8874u); /* GL_PROGRAM_ERROR_STRING_NV */
                    fprintf(stderr, "[GL-SHADER-ERR] Patched VP2.0 compile error at %d: %s\n",
                            (int)err_pos, err_str ? (const char*)err_str : "unknown");
                    p_glLoadProgramNV(target, id, len, str);
                }
            } else {
                p_glLoadProgramNV(target, id, len, str);
            }
        }
    } else if (strcmp(sym, "glProgramParameter4fNV") == 0) {
        if (p_glProgramParameter4fNV) p_glProgramParameter4fNV((GLenum)arg_u32(ctx, 0), arg_u32(ctx, 1), arg_f32(ctx, 2), arg_f32(ctx, 3), arg_f32(ctx, 4), arg_f32(ctx, 5));
    } else if (strcmp(sym, "glProgramParameter4fvNV") == 0) {
        if (p_glProgramParameter4fvNV) p_glProgramParameter4fvNV((GLenum)arg_u32(ctx, 0), arg_u32(ctx, 1), (const GLfloat*)arg_ptr(ctx, 2));
    } else if (strcmp(sym, "glProgramParameters4fvNV") == 0) {
        if (p_glProgramParameters4fvNV) p_glProgramParameters4fvNV((GLenum)arg_u32(ctx, 0), arg_u32(ctx, 1), arg_u32(ctx, 2), (const GLfloat*)arg_ptr(ctx, 3));
    } else if (strcmp(sym, "glTrackMatrixNV") == 0) {
        if (p_glTrackMatrixNV) p_glTrackMatrixNV((GLenum)arg_u32(ctx, 0), arg_u32(ctx, 1), (GLenum)arg_u32(ctx, 2), (GLenum)arg_u32(ctx, 3));
    }
    /* --- Hardware NV Occlusion Queries --- */
    else if (strcmp(sym, "glGenOcclusionQueriesNV") == 0) {
        if (p_glGenOcclusionQueriesNV) p_glGenOcclusionQueriesNV(arg_i32(ctx, 0), (GLuint*)arg_ptr(ctx, 1));
    } else if (strcmp(sym, "glBeginOcclusionQueryNV") == 0) {
        if (p_glBeginOcclusionQueryNV) p_glBeginOcclusionQueryNV(arg_u32(ctx, 0));
    } else if (strcmp(sym, "glEndOcclusionQueryNV") == 0) {
        if (p_glEndOcclusionQueryNV) p_glEndOcclusionQueryNV();
    } else if (strcmp(sym, "glGetOcclusionQueryuivNV") == 0) {
        if (p_glGetOcclusionQueryuivNV) p_glGetOcclusionQueryuivNV(arg_u32(ctx, 0), (GLenum)arg_u32(ctx, 1), (GLuint*)arg_ptr(ctx, 2));
    } else {
        fprintf(stderr, "[WARN] Unhandled GL PLT: %s\n", sym);
        ctx->eax = 0;
    }

    if (g_gl_debug && !g_headless && g_hglrc && !g_in_begin_end &&
        strcmp(sym, "glGetError") != 0 && strcmp(sym, "glBegin") != 0 &&
        strncmp(sym, "glut", 4) != 0 && g_gl_err_count < 30) {
        GLenum err = glGetError();
        if (err != GL_NO_ERROR) {
            g_gl_err_count++;
            fprintf(stderr, "[GL-ERR] #%d after %s -> 0x%04x (args: 0x%x, 0x%x, 0x%x, 0x%x)\n",
                    g_gl_err_count, sym, (unsigned)err,
                    arg_u32(ctx, 0), arg_u32(ctx, 1), arg_u32(ctx, 2), arg_u32(ctx, 3));
        }
    }

    ctx->esp += 4u;
    return 1;
}
