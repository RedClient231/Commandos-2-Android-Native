#include "win32/win32_common.hpp"
#include "lifted/comm2_decls.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#ifndef COMM2_HEADLESS_BUILD
#include <SDL.h>
#include <GLES3/gl3.h>
#endif

namespace comm2 {

namespace {

enum GfxComKind : uint32_t {
    COM_DDRAW   = 1,
    COM_SURFACE = 2,
    COM_CLIPPER = 3,
};

struct SurfaceObj {
    uint32_t guest_va = 0;
    uint32_t pixels_va = 0;
    int      width = 640;
    int      height = 480;
    int      bpp = 16;
    int      pitch = 1280;
    uint32_t r_mask = 0x0000F800u;
    uint32_t g_mask = 0x000007E0u;
    uint32_t b_mask = 0x0000001Fu;
    bool     is_primary = false;
    uint32_t hdc_handle = 0;
};

struct GfxState {
    uint32_t vt_ddraw = 0;
    uint32_t vt_surf = 0;
    uint32_t vt_clip = 0;

    int mode_w = 640;
    int mode_h = 480;
    int mode_bpp = 16;

    SurfaceObj* primary = nullptr;
    std::unordered_map<uint32_t, SurfaceObj*> hdc_map;
    uint32_t next_hdc = 0x00051000u;

    // Aspect-correct destination viewport in SDL window coordinates
    int win_w = 1280;
    int win_h = 720;
    int vp_x = 0, vp_y = 0, vp_w = 1280, vp_h = 720;

    // Touch gesture tracking for tactical RTS controls
    std::atomic<bool> rmb_mode{false};
    std::atomic<bool> pan_mode{false};
    std::atomic<int>  display_aspect{0}; // 0=4:3, 1=16:9 (1280x720), 2=FULL (native device aspect, 1:1 square pixels)
    std::atomic<bool> pending_res_switch{false};
    int  active_fingers = 0;
    bool finger_dragging = false;
    bool two_finger_fired = false;
    int  down_game_x = 0, down_game_y = 0;
    int  last_game_x = 0, last_game_y = 0;
    uint32_t down_ticks = 0;
    bool pan_key_l = false, pan_key_r = false, pan_key_u = false, pan_key_d = false;

    // Frame-paced synthetic tap queue so even 10ms taps hover 1 frame, press 2 frames, release cleanly!
    int  pending_click_stage = 0; // 0=idle, 1=press on next frame, 2=release after 2 frames
    int  pending_click_btn = 0;
    int  pending_click_x = 0, pending_click_y = 0;
    int  pending_click_frame = 0;

    // Official Commandos 2 cheat engine bridge (executed safely on the guest thread)
    std::mutex            cheat_mtx;
    std::vector<int>      cheat_queue;
    std::atomic<uint32_t> cheat_state_mask{0};
    std::atomic<bool>     teleport_armed{false};
    int  pending_tp_stage = 0; // 0=idle, 1=hovering at target so game updates world cursor hit before Shift+X
    int  pending_tp_x = 0, pending_tp_y = 0;
    int  pending_tp_frame = 0;

    // Coalesce partial cursor/dirty-rect blits onto PrimarySurface so we never swap mid-cursor-update
    bool primary_dirty = false;
    uint32_t last_present_ms = 0;

    std::atomic<bool> paused{false};

#ifndef COMM2_HEADLESS_BUILD
    SDL_Window*   sdl_win = nullptr;
    SDL_GLContext gl_ctx = nullptr;
    GLuint        prog = 0;
    GLuint        vao = 0;
    GLuint        vbo = 0;
    GLuint        tex = 0;
    int           tex_w = 0;
    int           tex_h = 0;
    bool          gl_ready = false;
#endif
};

GfxState g_gfx;

void compute_native_full_size(int& out_w, int& out_h) {
    int dw = g_gfx.win_w;
    int dh = g_gfx.win_h;
    if (dw <= 0 || dh <= 0) { dw = 2400; dh = 1080; }
    if (dw < dh) std::swap(dw, dh); // Always landscape
    double dev_aspect = static_cast<double>(dw) / static_cast<double>(dh);
    out_w = 1280; // Matches Commandos 2's native Mode 3 max width (zero internal scanline limit risk)
    int raw_h = static_cast<int>(std::lround(static_cast<double>(out_w) / dev_aspect));
    // Align to multiple of 8 (2400x1080 -> exact 1280x576, 1.875x uniform X & Y, 0% distortion!)
    out_h = std::clamp((raw_h + 4) & ~7, 480, 1024);
}

void compute_game_resolution(uint32_t cfg_mode, int& out_w, int& out_h) {
    int aspect = g_gfx.display_aspect.load(std::memory_order_acquire);
    if (aspect == 2) {
        compute_native_full_size(out_w, out_h);
        return;
    }
    if (aspect == 1) {
        out_w = 1280;
        out_h = 720;
        return;
    }
    switch (cfg_mode) {
        case 0:  out_w = 640;  out_h = 480;  break;
        case 1:  out_w = 800;  out_h = 600;  break;
        case 2:  out_w = 1024; out_h = 768;  break;
        case 3:  out_w = 1280; out_h = 1024; break;
        default: out_w = 640;  out_h = 480;  break;
    }
}

void update_viewport_rect() {
    if (g_gfx.win_w <= 0 || g_gfx.win_h <= 0 || g_gfx.mode_w <= 0 || g_gfx.mode_h <= 0) return;
    float win_aspect = static_cast<float>(g_gfx.win_w) / static_cast<float>(g_gfx.win_h);
    float game_aspect = static_cast<float>(g_gfx.mode_w) / static_cast<float>(g_gfx.mode_h);
    // In native FULL mode (in-game), snap sub-2% rounding residuals to exact edge-to-edge fill
    if (g_gfx.display_aspect.load(std::memory_order_acquire) == 2 &&
        g_gfx.mode_w > 640 && std::fabs(win_aspect - game_aspect) < 0.025f) {
        g_gfx.vp_x = 0;
        g_gfx.vp_y = 0;
        g_gfx.vp_w = g_gfx.win_w;
        g_gfx.vp_h = g_gfx.win_h;
        return;
    }
    if (win_aspect >= game_aspect) {
        g_gfx.vp_h = g_gfx.win_h;
        g_gfx.vp_w = static_cast<int>(std::round(static_cast<float>(g_gfx.win_h) * game_aspect));
        g_gfx.vp_x = (g_gfx.win_w - g_gfx.vp_w) / 2;
        g_gfx.vp_y = 0;
    } else {
        g_gfx.vp_w = g_gfx.win_w;
        g_gfx.vp_h = static_cast<int>(std::round(static_cast<float>(g_gfx.win_w) / game_aspect));
        g_gfx.vp_x = 0;
        g_gfx.vp_y = (g_gfx.win_h - g_gfx.vp_h) / 2;
    }
}

void map_window_to_game(float nx_px, float ny_px, int& gx, int& gy) {
    float rx = (nx_px - static_cast<float>(g_gfx.vp_x)) / std::max(1.0f, static_cast<float>(g_gfx.vp_w));
    float ry = (ny_px - static_cast<float>(g_gfx.vp_y)) / std::max(1.0f, static_cast<float>(g_gfx.vp_h));
    rx = std::clamp(rx, 0.0f, 1.0f);
    ry = std::clamp(ry, 0.0f, 1.0f);
    gx = std::clamp(static_cast<int>(rx * static_cast<float>(g_gfx.mode_w)), 0, std::max(0, g_gfx.mode_w - 1));
    gy = std::clamp(static_cast<int>(ry * static_cast<float>(g_gfx.mode_h)), 0, std::max(0, g_gfx.mode_h - 1));
}

#ifndef COMM2_HEADLESS_BUILD
GLuint compile_shader(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        C2_LOGE("GLES3 shader compile error: %s", log);
    }
    return s;
}

bool ensure_gl_window() {
    if (g_headless) return false;
    if (g_gfx.gl_ready) return true;

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

    uint32_t flags = SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN | SDL_WINDOW_FULLSCREEN;
    g_gfx.sdl_win = SDL_CreateWindow("Commandos 2", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                     0, 0, flags);
    if (!g_gfx.sdl_win) {
        C2_LOGE("SDL_CreateWindow failed: %s", SDL_GetError());
        return false;
    }
    g_gfx.gl_ctx = SDL_GL_CreateContext(g_gfx.sdl_win);
    if (!g_gfx.gl_ctx) {
        C2_LOGE("SDL_GL_CreateContext failed: %s", SDL_GetError());
        return false;
    }
    SDL_GL_SetSwapInterval(1);
    SDL_GL_GetDrawableSize(g_gfx.sdl_win, &g_gfx.win_w, &g_gfx.win_h);
    update_viewport_rect();

    const char* vs_src =
        "#version 300 es\n"
        "layout(location=0) in vec2 aPos;\n"
        "layout(location=1) in vec2 aUV;\n"
        "out highp vec2 vUV;\n"
        "void main() {\n"
        "  vUV = aUV;\n"
        "  gl_Position = vec4(aPos, 0.0, 1.0);\n"
        "}\n";
    const char* fs_src =
        "#version 300 es\n"
        "precision highp float;\n"
        "in highp vec2 vUV;\n"
        "uniform highp sampler2D uTex;\n"
        "out vec4 FragColor;\n"
        "void main() {\n"
        "  FragColor = vec4(texture(uTex, vUV).rgb, 1.0);\n"
        "}\n";

    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
    g_gfx.prog = glCreateProgram();
    glAttachShader(g_gfx.prog, vs);
    glAttachShader(g_gfx.prog, fs);
    glLinkProgram(g_gfx.prog);
    glDeleteShader(vs);
    glDeleteShader(fs);

    // Fullscreen triangle strip (top-left UV = (0,0), bottom-right UV = (1,1))
    const float verts[] = {
        -1.0f,  1.0f, 0.0f, 0.0f,
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
         1.0f, -1.0f, 1.0f, 1.0f,
    };
    glGenVertexArrays(1, &g_gfx.vao);
    glBindVertexArray(g_gfx.vao);
    glGenBuffers(1, &g_gfx.vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_gfx.vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<void*>(0));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<void*>(2 * sizeof(float)));

    glGenTextures(1, &g_gfx.tex);
    glBindTexture(GL_TEXTURE_2D, g_gfx.tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    g_gfx.gl_ready = true;
    C2_LOGI("GLES3 RGB565 Presenter ready: drawable=%dx%d, viewport=(%d,%d %dx%d), GL='%s'",
            g_gfx.win_w, g_gfx.win_h, g_gfx.vp_x, g_gfx.vp_y, g_gfx.vp_w, g_gfx.vp_h,
            reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
    return true;
}

void present_rgb565_surface(const SurfaceObj* src) {
    if (!src || !src->pixels_va || src->width <= 0 || src->height <= 0) return;
    g_frame_count++;
    if (g_headless) {
        if (g_frame_count <= 5 || (g_frame_count % 60) == 0) {
            C2_LOGI("[HEADLESS] Present frame #%d (%dx%dx%d)", g_frame_count, src->width, src->height, src->bpp);
        }
        return;
    }
    if (g_gfx.paused.load(std::memory_order_acquire)) return;
    if (!ensure_gl_window()) return;

    SDL_GL_GetDrawableSize(g_gfx.sdl_win, &g_gfx.win_w, &g_gfx.win_h);
    if (src->width != g_gfx.mode_w || src->height != g_gfx.mode_h) {
        g_gfx.mode_w = src->width;
        g_gfx.mode_h = src->height;
    }
    update_viewport_rect();

    const uint8_t* pixels = Guest::arena + src->pixels_va;
    glBindTexture(GL_TEXTURE_2D, g_gfx.tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 2);

    if (src->bpp == 16) {
        if (g_gfx.tex_w != src->width || g_gfx.tex_h != src->height) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB565, src->width, src->height, 0,
                         GL_RGB, GL_UNSIGNED_SHORT_5_6_5, pixels);
            g_gfx.tex_w = src->width;
            g_gfx.tex_h = src->height;
            C2_LOGI("Allocated GL_RGB565 texture %dx%d (viewport %d,%d %dx%d)",
                    src->width, src->height, g_gfx.vp_x, g_gfx.vp_y, g_gfx.vp_w, g_gfx.vp_h);
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, src->width, src->height,
                            GL_RGB, GL_UNSIGNED_SHORT_5_6_5, pixels);
        }
    } else {
        // Fallback for 32-bit XRGB8888 surface if ever created
        static std::vector<uint8_t> rgba_tmp;
        rgba_tmp.resize(static_cast<size_t>(src->width) * static_cast<size_t>(src->height) * 4u);
        for (int y = 0; y < src->height; ++y) {
            const uint8_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(src->pitch);
            uint8_t* dst = rgba_tmp.data() + static_cast<size_t>(y) * static_cast<size_t>(src->width) * 4u;
            for (int x = 0; x < src->width; ++x) {
                dst[x * 4 + 0] = row[x * 4 + 2];
                dst[x * 4 + 1] = row[x * 4 + 1];
                dst[x * 4 + 2] = row[x * 4 + 0];
                dst[x * 4 + 3] = 255;
            }
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        if (g_gfx.tex_w != src->width || g_gfx.tex_h != src->height) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, src->width, src->height, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, rgba_tmp.data());
            g_gfx.tex_w = src->width;
            g_gfx.tex_h = src->height;
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, src->width, src->height,
                            GL_RGBA, GL_UNSIGNED_BYTE, rgba_tmp.data());
        }
    }

    glViewport(0, 0, g_gfx.win_w, g_gfx.win_h);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    // GL viewport origin is bottom-left
    int gl_y = g_gfx.win_h - (g_gfx.vp_y + g_gfx.vp_h);
    glViewport(g_gfx.vp_x, gl_y, g_gfx.vp_w, g_gfx.vp_h);
    glUseProgram(g_gfx.prog);
    glBindVertexArray(g_gfx.vao);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_gfx.tex);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    SDL_GL_SwapWindow(g_gfx.sdl_win);
    g_gfx.primary_dirty = false;
    g_gfx.last_present_ms = SDL_GetTicks();

    if (g_frame_count <= 5 || (g_frame_count % 150) == 0) {
        C2_LOGI("Presented frame #%d (%dx%d RGB565)", g_frame_count, src->width, src->height);
    }
}
#else
void present_rgb565_surface(const SurfaceObj* src) {
    if (!src) return;
    g_frame_count++;
    if (g_frame_count <= 5 || (g_frame_count % 30) == 0) {
        C2_LOGI("[HEADLESS] Present frame #%d (%dx%dx%d)", g_frame_count, src->width, src->height, src->bpp);
    }
    if (g_max_frames > 0 && g_frame_count >= g_max_frames) {
        C2_LOGI("[HEADLESS] Reached max_frames=%d, exiting cleanly.", g_max_frames);
        std::exit(0);
    }
}
#endif

// Populate a 108-byte (0x6c) DirectDraw 1 DDSURFACEDESC struct
void fill_ddsd(Cpu& cpu, uint32_t ddsd_va, const SurfaceObj* s, bool include_surface_ptr) {
    if (!ddsd_va || !s) return;
    Guest::ensure_committed(ddsd_va, 0x6C);
    std::memset(cpu.mem + ddsd_va, 0, 0x6C);
    cpu.wr32(ddsd_va + 0x00, 0x6Cu);
    cpu.wr32(ddsd_va + 0x04, 0x0000100Fu); // DDSD_CAPS | HEIGHT | WIDTH | PITCH | PIXELFORMAT
    cpu.wr32(ddsd_va + 0x08, static_cast<uint32_t>(s->height));
    cpu.wr32(ddsd_va + 0x0C, static_cast<uint32_t>(s->width));
    cpu.wr32(ddsd_va + 0x10, static_cast<uint32_t>(s->pitch));
    if (include_surface_ptr) {
        cpu.wr32(ddsd_va + 0x24, s->pixels_va);
    }
    cpu.wr32(ddsd_va + 0x48, 0x20u); // ddpfPixelFormat.dwSize
    cpu.wr32(ddsd_va + 0x4C, 0x40u); // DDPF_RGB
    cpu.wr32(ddsd_va + 0x54, static_cast<uint32_t>(s->bpp));
    cpu.wr32(ddsd_va + 0x58, s->r_mask);
    cpu.wr32(ddsd_va + 0x5C, s->g_mask);
    cpu.wr32(ddsd_va + 0x60, s->b_mask);
    cpu.wr32(ddsd_va + 0x68, s->is_primary ? 0x200u : 0x840u);
}

void gfx_AddRef(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    ret_stdcall(cpu, 1, sl ? ++sl->ref_count : 1);
}
void gfx_Release(Cpu& cpu) {
    uint32_t obj = arg32(cpu, 0);
    ComSlot* sl = com_get_slot(cpu, obj);
    uint32_t rc = 0;
    if (sl && sl->ref_count > 0) {
        rc = --sl->ref_count;
        if (rc == 0) {
            if (sl->kind == COM_SURFACE && sl->impl) {
                auto* s = static_cast<SurfaceObj*>(sl->impl);
                if (g_gfx.primary == s) g_gfx.primary = nullptr;
                if (s->hdc_handle) g_gfx.hdc_map.erase(s->hdc_handle);
                if (s->pixels_va) Guest::heap_free(s->pixels_va);
                delete s;
            }
            com_destroy_slot(cpu, obj);
        }
    }
    ret_stdcall(cpu, 1, rc);
}
void gfx_ok_1(Cpu& cpu) { ret_stdcall(cpu, 1, 0); }
void gfx_ok_2(Cpu& cpu) { ret_stdcall(cpu, 2, 0); }
void gfx_ok_3(Cpu& cpu) { ret_stdcall(cpu, 3, 0); }
void gfx_ok_4(Cpu& cpu) { ret_stdcall(cpu, 4, 0); }
void gfx_ok_5(Cpu& cpu) { ret_stdcall(cpu, 5, 0); }
void gfx_ok_6(Cpu& cpu) { ret_stdcall(cpu, 6, 0); }

// -----------------------------------------------------------------------------
// IDirectDraw v1 COM VTable (23 slots)
// -----------------------------------------------------------------------------
void dd_CreateClipper(Cpu& cpu) {
    // slot 4 (+0x10): (this, dwFlags, lplpDDClipper, pUnkOuter)
    uint32_t pp_clip = arg32(cpu, 2);
    uint32_t obj = com_create_object(g_gfx.vt_clip, &g_gfx, COM_CLIPPER);
    if (pp_clip) cpu.wr32(pp_clip, obj);
    ret_stdcall(cpu, 4, 0);
}

void dd_CreateSurface(Cpu& cpu) {
    // slot 6 (+0x18): (this, lpDDSurfaceDesc, lplpDDSurface, pUnkOuter)
    uint32_t ddsd = arg32(cpu, 1), pp_surf = arg32(cpu, 2);
    uint32_t flags = ddsd ? cpu.rd32(ddsd + 0x04) : 0;
    uint32_t caps  = ddsd ? cpu.rd32(ddsd + 0x68) : 0;

    auto* s = new SurfaceObj();
    s->is_primary = (caps & 0x200u) != 0;
    if (!s->is_primary && (flags & 0x06u) == 0x06u) {
        s->height = static_cast<int>(cpu.rd32(ddsd + 0x08));
        s->width  = static_cast<int>(cpu.rd32(ddsd + 0x0C));
    } else {
        s->width  = g_gfx.mode_w;
        s->height = g_gfx.mode_h;
    }
    if (s->width <= 0) s->width = 640;
    if (s->height <= 0) s->height = 480;

    s->bpp = g_gfx.mode_bpp;
    if ((flags & 0x1000u) && ddsd) {
        uint32_t req_bpp = cpu.rd32(ddsd + 0x54);
        if (req_bpp == 16 || req_bpp == 24 || req_bpp == 32) {
            s->bpp = static_cast<int>(req_bpp);
            uint32_t rm = cpu.rd32(ddsd + 0x58);
            uint32_t gm = cpu.rd32(ddsd + 0x5C);
            uint32_t bm = cpu.rd32(ddsd + 0x60);
            if (rm && gm && bm) { s->r_mask = rm; s->g_mask = gm; s->b_mask = bm; }
        }
    }
    if (s->bpp == 16) {
        s->r_mask = 0x0000F800u; s->g_mask = 0x000007E0u; s->b_mask = 0x0000001Fu;
    }
    s->pitch = s->width * (s->bpp / 8);
    s->pixels_va = Guest::heap_alloc(static_cast<size_t>(s->pitch) * static_cast<size_t>(s->height) + 4096u, true);
    s->guest_va = com_create_object(g_gfx.vt_surf, s, COM_SURFACE);
    if (s->is_primary) g_gfx.primary = s;

    if (pp_surf) cpu.wr32(pp_surf, s->guest_va);
    if (s->is_primary || s->width >= 200 || s->height >= 200) {
        C2_LOGI("IDirectDraw::CreateSurface(%s %dx%dx%d, pixels=0x%08X) -> 0x%08X",
                s->is_primary ? "PRIMARY" : "OFFSCREEN", s->width, s->height, s->bpp, s->pixels_va, s->guest_va);
    }
    ret_stdcall(cpu, 4, 0);
}

void dd_EnumDisplayModes(Cpu& cpu) {
    // slot 8 (+0x20): (this, dwFlags, lpDDSurfaceDesc, lpContext, lpEnumModesCallback)
    uint32_t ctx = arg32(cpu, 3), cb = arg32(cpu, 4);
    if (cb) {
        int full_w = 1280, full_h = 576;
        compute_native_full_size(full_w, full_h);
        const struct { int w, h; } modes[] = {
            {640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 1024}, {full_w, full_h}
        };
        uint32_t ddsd_va = Guest::heap_alloc(0x80, true);
        for (const auto& m : modes) {
            SurfaceObj tmp{};
            tmp.width = m.w; tmp.height = m.h; tmp.bpp = 16; tmp.pitch = m.w * 2;
            fill_ddsd(cpu, ddsd_va, &tmp, false);
            uint32_t r = invoke_guest_stdcall(cpu, cb, {ddsd_va, ctx});
            if (r == 0) break; // DDENUMRET_CANCEL
        }
        Guest::heap_free(ddsd_va);
    }
    ret_stdcall(cpu, 5, 0);
}

void dd_SetDisplayMode(Cpu& cpu) {
    // slot 21 (+0x54): (this, w, h, bpp) -> IDirectDraw v1 takes 4 args (including this)!
    int w = argi32(cpu, 1), h = argi32(cpu, 2), bpp = argi32(cpu, 3);
    if (w > 0 && h > 0) {
        g_gfx.mode_w = w;
        g_gfx.mode_h = h;
    }
    if (bpp == 16 || bpp == 24 || bpp == 32) g_gfx.mode_bpp = bpp;
    update_viewport_rect();
    C2_LOGI("IDirectDraw::SetDisplayMode(%dx%dx%d)", g_gfx.mode_w, g_gfx.mode_h, g_gfx.mode_bpp);
    ret_stdcall(cpu, 4, 0);
}

// -----------------------------------------------------------------------------
// IDirectDrawClipper COM VTable (9 slots)
// -----------------------------------------------------------------------------
void clip_GetClipList(Cpu& cpu) {
    // slot 3 (+0x0c): (this, lpRect, lpClipList, lpdwSize)
    uint32_t lpClipList = arg32(cpu, 2), lpdwSize = arg32(cpu, 3);
    const uint32_t need = 32u + 16u; // RGNDATAHEADER (32) + 1 RECT (16)
    if (!lpClipList) {
        if (lpdwSize) cpu.wr32(lpdwSize, need);
        ret_stdcall(cpu, 4, 0);
        return;
    }
    Guest::ensure_committed(lpClipList, need);
    std::memset(cpu.mem + lpClipList, 0, need);
    cpu.wr32(lpClipList + 0, 32);
    cpu.wr32(lpClipList + 4, 1); // RDH_RECTANGLES
    cpu.wr32(lpClipList + 8, 1); // nCount = 1
    cpu.wr32(lpClipList + 12, 16);
    cpu.wr32(lpClipList + 16, 0);
    cpu.wr32(lpClipList + 20, 0);
    cpu.wr32(lpClipList + 24, static_cast<uint32_t>(g_gfx.mode_w));
    cpu.wr32(lpClipList + 28, static_cast<uint32_t>(g_gfx.mode_h));
    cpu.wr32(lpClipList + 32, 0);
    cpu.wr32(lpClipList + 36, 0);
    cpu.wr32(lpClipList + 40, static_cast<uint32_t>(g_gfx.mode_w));
    cpu.wr32(lpClipList + 44, static_cast<uint32_t>(g_gfx.mode_h));
    if (lpdwSize) cpu.wr32(lpdwSize, need);
    ret_stdcall(cpu, 4, 0);
}

// -----------------------------------------------------------------------------
// IDirectDrawSurface v1 COM VTable (36 slots)
// -----------------------------------------------------------------------------
void blit_surfaces_cpu(SurfaceObj* dst, int dx, int dy, int dw, int dh,
                       const SurfaceObj* src, int sx, int sy, int sw, int sh) {
    if (!dst || !src || !dst->pixels_va || !src->pixels_va) return;
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    int bpp_bytes = dst->bpp / 8;
    if (dst->bpp == src->bpp && dw == sw && dh == sh) {
        for (int y = 0; y < dh; ++y) {
            int yy_d = dy + y, yy_s = sy + y;
            if (yy_d < 0 || yy_d >= dst->height || yy_s < 0 || yy_s >= src->height) continue;
            int x0 = std::max(0, -dx);
            int x1 = std::min(dw, dst->width - dx);
            x0 = std::max(x0, -sx);
            x1 = std::min(x1, src->width - sx);
            if (x1 <= x0) continue;
            std::memcpy(Guest::arena + dst->pixels_va + yy_d * dst->pitch + (dx + x0) * bpp_bytes,
                        Guest::arena + src->pixels_va + yy_s * src->pitch + (sx + x0) * bpp_bytes,
                        static_cast<size_t>(x1 - x0) * static_cast<size_t>(bpp_bytes));
        }
    } else if (dst->bpp == 16 && src->bpp == 16) {
        for (int y = 0; y < dh; ++y) {
            int yy_d = dy + y;
            int yy_s = sy + (y * sh) / dh;
            if (yy_d < 0 || yy_d >= dst->height || yy_s < 0 || yy_s >= src->height) continue;
            uint16_t* dr = reinterpret_cast<uint16_t*>(Guest::arena + dst->pixels_va + yy_d * dst->pitch);
            const uint16_t* sr = reinterpret_cast<const uint16_t*>(Guest::arena + src->pixels_va + yy_s * src->pitch);
            for (int x = 0; x < dw; ++x) {
                int xx_d = dx + x;
                int xx_s = sx + (x * sw) / dw;
                if (xx_d >= 0 && xx_d < dst->width && xx_s >= 0 && xx_s < src->width) {
                    dr[xx_d] = sr[xx_s];
                }
            }
        }
    }
}

void surf_Blt(Cpu& cpu) {
    // slot 5 (+0x14): (this, lpDestRect, lpDDSrcSurface, lpSrcRect, dwFlags, lpDDBltFx)
    ComSlot* dsl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t rc_dst = arg32(cpu, 1);
    ComSlot* ssl = com_get_slot(cpu, arg32(cpu, 2));
    uint32_t rc_src = arg32(cpu, 3);
    if (!dsl || !dsl->impl) { ret_stdcall(cpu, 6, 0); return; }
    auto* dst = static_cast<SurfaceObj*>(dsl->impl);
    auto* src = (ssl && ssl->impl) ? static_cast<SurfaceObj*>(ssl->impl) : nullptr;

    if (src) {
        const bool same_full_size = (src->width == dst->width && src->height == dst->height && src->bpp == dst->bpp);
        if (dst->is_primary && !rc_src && same_full_size) {
            // Keep PrimarySurface CPU backing store 100% synced so partial cursor blits & readbacks
            // never composite onto a stale/black primary surface!
            if (dst->pixels_va && src->pixels_va && dst->pixels_va != src->pixels_va) {
                std::memcpy(Guest::arena + dst->pixels_va, Guest::arena + src->pixels_va,
                            static_cast<size_t>(dst->pitch) * static_cast<size_t>(dst->height));
            }
            present_rgb565_surface(dst);
        } else {
            int dx = 0, dy = 0, dw = dst->width, dh = dst->height;
            int sx = 0, sy = 0, sw = src->width, sh = src->height;
            if (rc_dst) {
                dx = static_cast<int32_t>(cpu.rd32(rc_dst + 0));
                dy = static_cast<int32_t>(cpu.rd32(rc_dst + 4));
                dw = static_cast<int32_t>(cpu.rd32(rc_dst + 8)) - dx;
                dh = static_cast<int32_t>(cpu.rd32(rc_dst + 12)) - dy;
            }
            if (rc_src) {
                sx = static_cast<int32_t>(cpu.rd32(rc_src + 0));
                sy = static_cast<int32_t>(cpu.rd32(rc_src + 4));
                sw = static_cast<int32_t>(cpu.rd32(rc_src + 8)) - sx;
                sh = static_cast<int32_t>(cpu.rd32(rc_src + 12)) - sy;
            }
            if (dst->is_primary && same_full_size && sx == 0 && sy == 0 && sw == src->width && sh == src->height &&
                dx == 0 && dy == 0 && dw == dst->width && dh == dst->height) {
                if (dst->pixels_va && src->pixels_va && dst->pixels_va != src->pixels_va) {
                    std::memcpy(Guest::arena + dst->pixels_va, Guest::arena + src->pixels_va,
                                static_cast<size_t>(dst->pitch) * static_cast<size_t>(dst->height));
                }
                present_rgb565_surface(dst);
            } else {
                blit_surfaces_cpu(dst, dx, dy, dw, dh, src, sx, sy, sw, sh);
                if (dst->is_primary) {
                    // Partial cursor/dirty-rect blit: defer swap until full-frame Present (or pump fallback)
                    // so we never present half-erased cursor updates or burn extra GPU uploads!
                    g_gfx.primary_dirty = true;
                }
            }
        }
    }
    ret_stdcall(cpu, 6, 0);
}

void surf_BltFast(Cpu& cpu) {
    // slot 7 (+0x1c): (this, dwX, dwY, lpDDSrcSurface, lpSrcRect, dwTrans)
    ComSlot* dsl = com_get_slot(cpu, arg32(cpu, 0));
    int dx = argi32(cpu, 1), dy = argi32(cpu, 2);
    ComSlot* ssl = com_get_slot(cpu, arg32(cpu, 3));
    uint32_t rc_src = arg32(cpu, 4);
    if (dsl && dsl->impl && ssl && ssl->impl) {
        auto* dst = static_cast<SurfaceObj*>(dsl->impl);
        auto* src = static_cast<SurfaceObj*>(ssl->impl);
        int sx = 0, sy = 0, sw = src->width, sh = src->height;
        if (rc_src) {
            sx = static_cast<int32_t>(cpu.rd32(rc_src + 0));
            sy = static_cast<int32_t>(cpu.rd32(rc_src + 4));
            sw = static_cast<int32_t>(cpu.rd32(rc_src + 8)) - sx;
            sh = static_cast<int32_t>(cpu.rd32(rc_src + 12)) - sy;
        }
        blit_surfaces_cpu(dst, dx, dy, sw, sh, src, sx, sy, sw, sh);
        if (dst->is_primary) {
            if (sw == dst->width && sh == dst->height && dx == 0 && dy == 0) {
                present_rgb565_surface(dst);
            } else {
                g_gfx.primary_dirty = true;
            }
        }
    }
    ret_stdcall(cpu, 6, 0);
}

void surf_GetDC(Cpu& cpu) {
    // slot 17 (+0x44): (this, lphDC)
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t out = arg32(cpu, 1);
    uint32_t hdc = 0;
    if (sl && sl->impl) {
        auto* s = static_cast<SurfaceObj*>(sl->impl);
        if (!s->hdc_handle) {
            s->hdc_handle = g_gfx.next_hdc++;
            g_gfx.hdc_map[s->hdc_handle] = s;
        }
        hdc = s->hdc_handle;
    }
    if (out) cpu.wr32(out, hdc);
    ret_stdcall(cpu, 2, 0);
}

void surf_GetSurfaceDesc(Cpu& cpu) {
    // slot 22 (+0x58): (this, lpDDSurfaceDesc)
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t ddsd = arg32(cpu, 1);
    if (sl && sl->impl && ddsd) {
        fill_ddsd(cpu, ddsd, static_cast<SurfaceObj*>(sl->impl), false);
    }
    ret_stdcall(cpu, 2, 0);
}

void surf_Lock(Cpu& cpu) {
    // slot 25 (+0x64): (this, lpDestRect, lpDDSurfaceDesc, dwFlags, hEvent)
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t ddsd = arg32(cpu, 2);
    if (sl && sl->impl && ddsd) {
        fill_ddsd(cpu, ddsd, static_cast<SurfaceObj*>(sl->impl), true);
    }
    ret_stdcall(cpu, 5, 0);
}

void surf_Unlock(Cpu& cpu) {
    // slot 32 (+0x80): (this, lpSurfaceData) -> IDirectDrawSurface v1 takes 2 args!
    ret_stdcall(cpu, 2, 0);
}

} // namespace

void gfx_init_subsystem() {
    LiftedFn dd[23];
    for (auto& f : dd) f = &gfx_ok_2;
    dd[0]  = &gfx_ok_3;            // QueryInterface (+0x00)
    dd[1]  = &gfx_AddRef;          // AddRef (+0x04)
    dd[2]  = &gfx_Release;         // Release (+0x08)
    dd[3]  = &gfx_ok_1;            // Compact (+0x0c)
    dd[4]  = &dd_CreateClipper;    // CreateClipper (+0x10)
    dd[5]  = &gfx_ok_5;            // CreatePalette (+0x14)
    dd[6]  = &dd_CreateSurface;    // CreateSurface (+0x18)
    dd[7]  = &gfx_ok_3;            // DuplicateSurface (+0x1c)
    dd[8]  = &dd_EnumDisplayModes; // EnumDisplayModes (+0x20)
    dd[9]  = &gfx_ok_5;            // EnumSurfaces (+0x24)
    dd[10] = &gfx_ok_1;            // FlipToGDISurface (+0x28)
    dd[11] = &gfx_ok_3;            // GetCaps (+0x2c)
    dd[12] = &gfx_ok_2;            // GetDisplayMode (+0x30)
    dd[13] = &gfx_ok_3;            // GetFourCCCodes (+0x34)
    dd[14] = &gfx_ok_2;            // GetGDISurface (+0x38)
    dd[15] = &gfx_ok_2;            // GetMonitorFrequency (+0x3c)
    dd[16] = &gfx_ok_2;            // GetScanLine (+0x40)
    dd[17] = &gfx_ok_2;            // GetVerticalBlankStatus (+0x44)
    dd[18] = &gfx_ok_2;            // Initialize (+0x48)
    dd[19] = &gfx_ok_1;            // RestoreDisplayMode (+0x4c)
    dd[20] = &gfx_ok_3;            // SetCooperativeLevel (+0x50)
    dd[21] = &dd_SetDisplayMode;   // SetDisplayMode (+0x54)
    dd[22] = &gfx_ok_3;            // WaitForVerticalBlank (+0x58)
    g_gfx.vt_ddraw = com_create_vtable(dd, 23, "IDirectDraw");

    LiftedFn surf[36];
    for (auto& f : surf) f = &gfx_ok_2;
    surf[0]  = &gfx_ok_3;           // QueryInterface (+0x00)
    surf[1]  = &gfx_AddRef;         // AddRef (+0x04)
    surf[2]  = &gfx_Release;        // Release (+0x08)
    surf[5]  = &surf_Blt;           // Blt (+0x14)
    surf[7]  = &surf_BltFast;       // BltFast (+0x1c)
    surf[11] = &gfx_ok_3;           // Flip (+0x2c)
    surf[17] = &surf_GetDC;         // GetDC (+0x44)
    surf[22] = &surf_GetSurfaceDesc;// GetSurfaceDesc (+0x58)
    surf[24] = &gfx_ok_1;           // IsLost (+0x60) -> DD_OK
    surf[25] = &surf_Lock;          // Lock (+0x64)
    surf[26] = &gfx_ok_2;           // ReleaseDC (+0x68)
    surf[27] = &gfx_ok_1;           // Restore (+0x6c)
    surf[28] = &gfx_ok_2;           // SetClipper (+0x70)
    surf[29] = &gfx_ok_3;           // SetColorKey (+0x74)
    surf[31] = &gfx_ok_2;           // SetPalette (+0x7c)
    surf[32] = &surf_Unlock;        // Unlock (+0x80)
    g_gfx.vt_surf = com_create_vtable(surf, 36, "IDirectDrawSurface");

    LiftedFn clip[9] = {
        &gfx_ok_3, &gfx_AddRef, &gfx_Release,
        &clip_GetClipList, &gfx_ok_2, &gfx_ok_3, &gfx_ok_2, &gfx_ok_3, &gfx_ok_3
    };
    g_gfx.vt_clip = com_create_vtable(clip, 9, "IDirectDrawClipper");
}

void gfx_shutdown_subsystem() {
#ifndef COMM2_HEADLESS_BUILD
    if (g_gfx.gl_ready) {
        if (g_gfx.tex) glDeleteTextures(1, &g_gfx.tex);
        if (g_gfx.vbo) glDeleteBuffers(1, &g_gfx.vbo);
        if (g_gfx.vao) glDeleteVertexArrays(1, &g_gfx.vao);
        if (g_gfx.prog) glDeleteProgram(g_gfx.prog);
        g_gfx.gl_ready = false;
    }
    if (g_gfx.gl_ctx) { SDL_GL_DeleteContext(g_gfx.gl_ctx); g_gfx.gl_ctx = nullptr; }
    if (g_gfx.sdl_win) { SDL_DestroyWindow(g_gfx.sdl_win); g_gfx.sdl_win = nullptr; }
#endif
}

void gfx_get_logical_size(int& w, int& h) {
    w = g_gfx.mode_w;
    h = g_gfx.mode_h;
}

void gfx_gdi_bitblt(uint32_t dst_hdc, int dx, int dy, int w, int h,
                    uint32_t src_hdc, int sx, int sy) {
    auto dit = g_gfx.hdc_map.find(dst_hdc);
    auto sit = g_gfx.hdc_map.find(src_hdc);
    if (dit != g_gfx.hdc_map.end() && sit != g_gfx.hdc_map.end()) {
        SurfaceObj* dst = dit->second;
        SurfaceObj* src = sit->second;
        blit_surfaces_cpu(dst, dx, dy, w, h, src, sx, sy, w, h);
        if (dst->is_primary) {
            if (w >= dst->width && h >= dst->height && dx == 0 && dy == 0) {
                present_rgb565_surface(dst);
            } else {
                g_gfx.primary_dirty = true;
            }
        }
    }
}

void gfx_gdi_stretchblt(uint32_t dst_hdc, int dx, int dy, int dw, int dh,
                        uint32_t src_hdc, int sx, int sy, int sw, int sh) {
    auto dit = g_gfx.hdc_map.find(dst_hdc);
    auto sit = g_gfx.hdc_map.find(src_hdc);
    if (dit != g_gfx.hdc_map.end() && sit != g_gfx.hdc_map.end()) {
        SurfaceObj* dst = dit->second;
        SurfaceObj* src = sit->second;
        blit_surfaces_cpu(dst, dx, dy, dw, dh, src, sx, sy, sw, sh);
        if (dst->is_primary) present_rgb565_surface(dst);
    }
}

void gfx_set_rmb_mode(bool rmb_mode) { g_gfx.rmb_mode.store(rmb_mode, std::memory_order_release); }
void gfx_set_pan_mode(bool pan_mode) { g_gfx.pan_mode.store(pan_mode, std::memory_order_release); }
void gfx_set_display_aspect(int mode) {
    int clamped = std::clamp(mode, 0, 2);
    g_gfx.display_aspect.store(clamped, std::memory_order_release);
    g_gfx.pending_res_switch.store(true, std::memory_order_release);
    static const char* kNames[] = {"4:3", "16:9", "FULL"};
    C2_LOGI("Display aspect mode set to %d (%s)", clamped, kNames[clamped]);
}

void gfx_exec_cheat(int cmd) {
    std::lock_guard<std::mutex> lk(g_gfx.cheat_mtx);
    g_gfx.cheat_queue.push_back(cmd);
}

uint32_t gfx_get_cheat_state() {
    return g_gfx.cheat_state_mask.load(std::memory_order_acquire);
}

static bool is_valid_guest_ptr(uint32_t ptr) {
    return ptr >= 0x00400000u && ptr < 0x7FFF0000u;
}

static void invoke_scene_cheat_handler(Cpu& cpu, LiftedFn fn, uint32_t scene_ptr,
                                       uint32_t arg1, uint32_t arg2) {
    if (!fn || !scene_ptr) return;
    const uint32_t saved_eax = cpu.eax, saved_ecx = cpu.ecx, saved_edx = cpu.edx;
    const uint32_t saved_ebx = cpu.ebx, saved_esi = cpu.esi, saved_edi = cpu.edi, saved_ebp = cpu.ebp;
    const uint32_t saved_esp = cpu.esp;

    // Official fn_0060ea50 cheat handlers are __thiscall(g_Scene, arg1, arg2), ret 8 (esp += 12)
    cpu.push32(arg2);
    cpu.push32(arg1);
    cpu.ecx = scene_ptr;
    cpu.push32(0xDEADCAFEu);
    fn(cpu);

    if (cpu.esp != saved_esp) {
        C2_LOGW("Cheat handler ESP mismatch: expected 0x%08X got 0x%08X (restoring)", saved_esp, cpu.esp);
        cpu.esp = saved_esp;
    }
    cpu.eax = saved_eax; cpu.ecx = saved_ecx; cpu.edx = saved_edx;
    cpu.ebx = saved_ebx; cpu.esi = saved_esi; cpu.edi = saved_edi; cpu.ebp = saved_ebp;
}

static bool is_fps_trace_active(const Cpu& cpu, uint32_t scene_ptr) {
    if (!is_valid_guest_ptr(scene_ptr)) return false;
    uint32_t list_head = scene_ptr + 0x04u;
    uint32_t count = cpu.rd32(scene_ptr + 0x10u);
    if (count == 0 || count > 64u) return false;
    uint32_t cur = cpu.rd32(list_head);
    for (uint32_t i = 0; i < 64u && cur != list_head && is_valid_guest_ptr(cur); ++i) {
        uint32_t data = cpu.rd32(cur + 0x08u);
        if (is_valid_guest_ptr(data) && cpu.rd32(data) == 0u) {
            return true;
        }
        cur = cpu.rd32(cur);
    }
    return false;
}

static void update_cheat_state_snapshot(const Cpu& cpu) {
    uint32_t game_sess = cpu.rd32(0x00B58488u);
    uint32_t scene_ptr = cpu.rd32(0x00B5A650u);
    const bool in_mission = is_valid_guest_ptr(game_sess) && is_valid_guest_ptr(scene_ptr) && g_gfx.mode_w > 640;

    if (!in_mission && g_gfx.teleport_armed.load(std::memory_order_acquire)) {
        g_gfx.teleport_armed.store(false, std::memory_order_release);
        g_gfx.pending_tp_stage = 0;
    }

    uint32_t mask = 0u;
    if (in_mission) mask |= 0x01u;
    if (is_valid_guest_ptr(game_sess)) {
        if (cpu.rd8(game_sess + 0xEAu) != 0) mask |= 0x02u; // GONZOANDJON master flag
        if (cpu.rd8(game_sess + 0x01u) != 0) mask |= 0x04u; // Invulnerable (Ctrl+I, red 'I')
        if (cpu.rd8(game_sess + 0x03u) != 0) mask |= 0x08u; // Invisible (Ctrl+V, red 'V')
    }
    if (in_mission && is_fps_trace_active(cpu, scene_ptr)) {
        mask |= 0x10u; // Traza Fps (Ctrl+-)
    }
    if (g_gfx.teleport_armed.load(std::memory_order_acquire)) {
        mask |= 0x20u; // Tap-to-Teleport armed (Shift+X)
    }
    g_gfx.cheat_state_mask.store(mask, std::memory_order_release);
}

static void process_cheat_commands(Cpu& cpu) {
    std::vector<int> pending;
    {
        std::lock_guard<std::mutex> lk(g_gfx.cheat_mtx);
        if (!g_gfx.cheat_queue.empty()) pending.swap(g_gfx.cheat_queue);
    }

    uint32_t game_sess = cpu.rd32(0x00B58488u);
    uint32_t scene_ptr = cpu.rd32(0x00B5A650u);
    const bool in_mission = is_valid_guest_ptr(game_sess) && is_valid_guest_ptr(scene_ptr) && g_gfx.mode_w > 640;

    for (int cmd : pending) {
        if (!is_valid_guest_ptr(game_sess)) {
            C2_LOGW("Cheat cmd=%d ignored (game_sess=0)", cmd);
            continue;
        }
        switch (cmd) {
            case 1: { // Toggle GONZOANDJON master cheat mode (+0xEA)
                uint8_t next = cpu.rd8(game_sess + 0xEAu) ? 0u : 1u;
                cpu.wr8(game_sess + 0xEAu, next);
                C2_LOGI("Official Cheat: GONZOANDJON = %u", next);
                break;
            }
            case 2: { // Toggle Invincibility / God Mode (Ctrl+I -> +0x01, faction-0 Commandos & Allies only)
                uint8_t next = cpu.rd8(game_sess + 0x01u) ? 0u : 1u;
                if (next) cpu.wr8(game_sess + 0xEAu, 1u);
                cpu.wr8(game_sess + 0x01u, next);
                C2_LOGI("Official Cheat: Invincibility (Ctrl+I) = %u", next);
                break;
            }
            case 3: { // Toggle Invisibility (Ctrl+V -> fn_0060f400 / +0x03)
                uint8_t cur = cpu.rd8(game_sess + 0x03u);
                if (!cur) cpu.wr8(game_sess + 0xEAu, 1u);
                if (in_mission) {
                    invoke_scene_cheat_handler(cpu, &fn_0060f400, scene_ptr, 0xFFFFFFFFu, 0xFFFFFFFFu);
                } else {
                    cpu.wr8(game_sess + 0x03u, cur ? 0u : 1u);
                }
                C2_LOGI("Official Cheat: Invisibility (Ctrl+V) = %u", cpu.rd8(game_sess + 0x03u));
                break;
            }
            case 4: { // Toggle Tap-to-Teleport mode (Shift+X -> fn_0060f460)
                if (!in_mission) {
                    g_gfx.teleport_armed.store(false, std::memory_order_release);
                    g_gfx.pending_tp_stage = 0;
                    break;
                }
                bool next = !g_gfx.teleport_armed.load(std::memory_order_acquire);
                if (next) {
                    cpu.wr8(game_sess + 0xEAu, 1u);
                    g_gfx.rmb_mode.store(false, std::memory_order_release);
                    g_gfx.pan_mode.store(false, std::memory_order_release);
                } else {
                    g_gfx.pending_tp_stage = 0;
                }
                g_gfx.teleport_armed.store(next, std::memory_order_release);
                C2_LOGI("Official Cheat: Teleport Mode (Shift+X) = %d", next ? 1 : 0);
                break;
            }
            case 5: { // Toggle Show FPS (Ctrl+- -> fn_0060f3b0(g_Scene, 0, -1))
                if (!in_mission) break;
                bool was_on = is_fps_trace_active(cpu, scene_ptr);
                if (!was_on) cpu.wr8(game_sess + 0xEAu, 1u);
                invoke_scene_cheat_handler(cpu, &fn_0060f3b0, scene_ptr, 0u, 0xFFFFFFFFu);
                C2_LOGI("Official Cheat: Show FPS (Ctrl+-) = %d", is_fps_trace_active(cpu, scene_ptr) ? 1 : 0);
                break;
            }
            case 6: { // Complete / Win Current Mission (Ctrl+Shift+N -> fn_0060f010)
                if (!in_mission) break;
                cpu.wr8(game_sess + 0xEAu, 1u);
                g_gfx.teleport_armed.store(false, std::memory_order_release);
                g_gfx.pending_tp_stage = 0;
                invoke_scene_cheat_handler(cpu, &fn_0060f010, scene_ptr, 0xFFFFFFFFu, 0xFFFFFFFFu);
                C2_LOGI("Official Cheat: Complete Mission (Ctrl+Shift+N) triggered");
                break;
            }
            case 7: { // Previous Scenario / Interior Area (Home -> fn_0060f090)
                if (!in_mission) break;
                cpu.wr8(game_sess + 0xEAu, 1u);
                invoke_scene_cheat_handler(cpu, &fn_0060f090, scene_ptr, 0xFFFFFFFFu, 0xFFFFFFFFu);
                C2_LOGI("Official Cheat: Prev Scenario (Home) triggered");
                break;
            }
            case 8: { // Next Scenario / Interior Area (End -> fn_0060f0a0)
                if (!in_mission) break;
                cpu.wr8(game_sess + 0xEAu, 1u);
                invoke_scene_cheat_handler(cpu, &fn_0060f0a0, scene_ptr, 0xFFFFFFFFu, 0xFFFFFFFFu);
                C2_LOGI("Official Cheat: Next Scenario (End) triggered");
                break;
            }
            case 9: { // Reset ALL official cheats OFF
                cpu.wr8(game_sess + 0x01u, 0u);
                cpu.wr8(game_sess + 0x02u, 0u);
                cpu.wr8(game_sess + 0x03u, 0u);
                cpu.wr8(game_sess + 0xEAu, 0u);
                g_gfx.teleport_armed.store(false, std::memory_order_release);
                g_gfx.pending_tp_stage = 0;
                if (in_mission && is_fps_trace_active(cpu, scene_ptr)) {
                    invoke_scene_cheat_handler(cpu, &fn_0060f3b0, scene_ptr, 0u, 0xFFFFFFFFu);
                }
                C2_LOGI("Official Cheats: ALL OFF");
                break;
            }
            default:
                break;
        }
    }

    // Frame-paced Tap-to-Teleport execution: SDL_FINGERUP already posted WM_MOUSEMOVE once;
    // simply wait 2 rendered frames (NEVER re-post WM_MOUSEMOVE inside PeekMessageA!) so
    // comm2.exe raycasts the exact 3D ground coordinate into (g_Scene->m_18 + 0x114), then run Shift+X!
    if (g_gfx.pending_tp_stage == 1 && g_frame_count >= g_gfx.pending_tp_frame + 2) {
        g_gfx.pending_tp_stage = 0;
        g_gfx.teleport_armed.store(false, std::memory_order_release);
        if (in_mission) {
            uint32_t m18 = cpu.rd32(scene_ptr + 0x18u);
            uint32_t sel = is_valid_guest_ptr(m18) ? cpu.rd32(m18 + 0x84u) : 0u;
            uint32_t hit = is_valid_guest_ptr(m18) ? cpu.rd32(m18 + 0x114u) : 0u;
            uint32_t sec = is_valid_guest_ptr(hit) ? cpu.rd32(hit + 0x18u) : 0u;
            C2_LOGI("Official Cheat: Teleport (Shift+X) at (%d,%d) sel=0x%08X hit=0x%08X sec=0x%08X",
                    g_gfx.pending_tp_x, g_gfx.pending_tp_y, sel, hit, sec);
            invoke_scene_cheat_handler(cpu, &fn_0060f460, scene_ptr, 0xFFFFFFFFu, 0xFFFFFFFFu);
        }
    }

    update_cheat_state_snapshot(cpu);
}
void gfx_on_app_pause()  { g_gfx.paused.store(true, std::memory_order_release); audio_set_paused(true); }
void gfx_on_app_resume() { g_gfx.paused.store(false, std::memory_order_release); audio_set_paused(false); }

// Surgical overrides for Config::GetCurrentWidth/Height/Size (0x004ecfd0 / 0x004ed010 / 0x004ed070)
void shim_cfg_get_width(Cpu& cpu) {
    uint32_t mode = cpu.ecx ? cpu.rd32(cpu.ecx + 0x54u) : 2u;
    int w = 1024, h = 768;
    compute_game_resolution(mode, w, h);
    cpu.eax = static_cast<uint32_t>(w);
    cpu.esp += 4u;
}

void shim_cfg_get_height(Cpu& cpu) {
    uint32_t mode = cpu.ecx ? cpu.rd32(cpu.ecx + 0x54u) : 2u;
    int w = 1024, h = 768;
    compute_game_resolution(mode, w, h);
    cpu.eax = static_cast<uint32_t>(h);
    cpu.esp += 4u;
}

void shim_cfg_get_size(Cpu& cpu) {
    uint32_t mode = cpu.ecx ? cpu.rd32(cpu.ecx + 0x54u) : 2u;
    uint32_t out_ptr = cpu.rd32(cpu.esp + 4u);
    int w = 1024, h = 768;
    compute_game_resolution(mode, w, h);
    if (out_ptr) {
        cpu.wr32(out_ptr + 0u, static_cast<uint32_t>(w));
        cpu.wr32(out_ptr + 4u, static_cast<uint32_t>(h));
    }
    cpu.eax = out_ptr; // MSVC RVO returns out_ptr in EAX (verified at 0x00516389)
    cpu.esp += 8u;
}

static void maybe_apply_live_resolution_switch(Cpu& cpu) {
    if (!g_gfx.pending_res_switch.exchange(false, std::memory_order_acq_rel)) return;
    static bool in_switch = false;
    if (in_switch) return;

    // Only live-switch during active gameplay (>640px wide, with display manager & mission session alive).
    // 640x480 fixed-art menus stay 4:3 (never stretched/flat), and new missions automatically read display_aspect!
    uint32_t disp_mgr  = cpu.rd32(0x00B58654u);
    uint32_t game_sess = cpu.rd32(0x00B58488u);
    uint32_t scene_ptr = cpu.rd32(0x00B5A650u);
    uint32_t cfg_obj   = cpu.rd32(0x00B58490u);
    if (!disp_mgr || !game_sess || !scene_ptr || g_gfx.mode_w <= 640) {
        update_viewport_rect();
        return;
    }

    uint32_t cfg_mode = cfg_obj ? cpu.rd32(cfg_obj + 0x54u) : 2u;
    int new_w = 1024, new_h = 768;
    compute_game_resolution(cfg_mode, new_w, new_h);
    if (new_w == g_gfx.mode_w && new_h == g_gfx.mode_h) {
        update_viewport_rect();
        return;
    }

    C2_LOGI("Live in-game resolution switch: %dx%d -> %dx%d (drawable=%dx%d)",
            g_gfx.mode_w, g_gfx.mode_h, new_w, new_h, g_gfx.win_w, g_gfx.win_h);
    in_switch = true;
    const uint32_t saved_eax = cpu.eax, saved_ecx = cpu.ecx, saved_edx = cpu.edx;
    const uint32_t saved_ebx = cpu.ebx, saved_esi = cpu.esi, saved_edi = cpu.edi, saved_ebp = cpu.ebp;
    const uint32_t saved_esp = cpu.esp;

    // Commandos 2's native __cdecl live resolution switcher: fn_00402120(int width, int height)
    // Recreates DirectDraw surfaces and re-anchors 3D viewport, HUD, Tactical Map, and Minimap live!
    cpu.push32(static_cast<uint32_t>(new_h));
    cpu.push32(static_cast<uint32_t>(new_w));
    cpu.push32(0xDEADCAFEu);
    fn_00402120(cpu);
    cpu.esp += 8u;
    if (cpu.esp != saved_esp) {
        C2_LOGW("fn_00402120 ESP mismatch: expected 0x%08X got 0x%08X (restoring)", saved_esp, cpu.esp);
        cpu.esp = saved_esp;
    }

    cpu.eax = saved_eax; cpu.ecx = saved_ecx; cpu.edx = saved_edx;
    cpu.ebx = saved_ebx; cpu.esi = saved_esi; cpu.edi = saved_edi; cpu.ebp = saved_ebp;
    in_switch = false;
    update_viewport_rect();
    C2_LOGI("Live resolution switch complete: mode=%dx%d viewport=(%d,%d %dx%d)",
            g_gfx.mode_w, g_gfx.mode_h, g_gfx.vp_x, g_gfx.vp_y, g_gfx.vp_w, g_gfx.vp_h);
}

static void set_pan_keys(bool l, bool r, bool u, bool d) {
    if (l != g_gfx.pan_key_l) { g_gfx.pan_key_l = l; input_inject_vk(0x25, 0x4B, l); }
    if (r != g_gfx.pan_key_r) { g_gfx.pan_key_r = r; input_inject_vk(0x27, 0x4D, r); }
    if (u != g_gfx.pan_key_u) { g_gfx.pan_key_u = u; input_inject_vk(0x26, 0x48, u); }
    if (d != g_gfx.pan_key_d) { g_gfx.pan_key_d = d; input_inject_vk(0x28, 0x50, d); }
}

static void schedule_click(int btn, int gx, int gy) {
    // Finish any prior held click before starting a new one
    if (g_gfx.pending_click_stage == 2) {
        input_on_mouse_button(g_gfx.pending_click_btn, false, g_gfx.pending_click_x, g_gfx.pending_click_y);
    }
    input_on_mouse_move(gx, gy);
    g_gfx.pending_click_btn = btn;
    g_gfx.pending_click_x = gx;
    g_gfx.pending_click_y = gy;
    g_gfx.pending_click_frame = g_frame_count;
    g_gfx.pending_click_stage = 1;
}

static void tick_pending_click() {
    if (g_gfx.pending_click_stage == 1 && g_frame_count >= g_gfx.pending_click_frame + 1) {
        input_on_mouse_move(g_gfx.pending_click_x, g_gfx.pending_click_y);
        input_on_mouse_button(g_gfx.pending_click_btn, true, g_gfx.pending_click_x, g_gfx.pending_click_y);
        g_gfx.pending_click_frame = g_frame_count;
        g_gfx.pending_click_stage = 2;
    } else if (g_gfx.pending_click_stage == 2 && g_frame_count >= g_gfx.pending_click_frame + 2) {
        input_on_mouse_button(g_gfx.pending_click_btn, false, g_gfx.pending_click_x, g_gfx.pending_click_y);
        g_gfx.pending_click_stage = 0;
    }
}

void gfx_pump_events(Cpu& cpu, bool /*blocking*/) {
#ifndef COMM2_HEADLESS_BUILD
    if (g_headless) return;
    maybe_apply_live_resolution_switch(cpu);
    process_cheat_commands(cpu);
    tick_pending_click();
    if (g_gfx.primary_dirty && g_gfx.primary) {
        uint32_t now = SDL_GetTicks();
        if (now - g_gfx.last_present_ms >= 33u) {
            present_rgb565_surface(g_gfx.primary);
        }
    }
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
            case SDL_QUIT:
                win32_post_guest_msg(0x0012u, 0, 0); // WM_QUIT
                break;
            case SDL_APP_WILLENTERBACKGROUND:
            case SDL_APP_DIDENTERBACKGROUND:
                gfx_on_app_pause();
                break;
            case SDL_APP_WILLENTERFOREGROUND:
            case SDL_APP_DIDENTERFOREGROUND:
                gfx_on_app_resume();
                break;
            case SDL_WINDOWEVENT:
                if (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || ev.window.event == SDL_WINDOWEVENT_RESIZED) {
                    if (g_gfx.sdl_win) {
                        SDL_GL_GetDrawableSize(g_gfx.sdl_win, &g_gfx.win_w, &g_gfx.win_h);
                        update_viewport_rect();
                        if (g_gfx.display_aspect.load(std::memory_order_acquire) == 2 && g_gfx.mode_w > 640) {
                            g_gfx.pending_res_switch.store(true, std::memory_order_release);
                        }
                    }
                }
                break;
            case SDL_KEYDOWN:
            case SDL_KEYUP:
                input_on_key_sdl(ev.key.keysym.scancode, ev.key.keysym.sym, ev.type == SDL_KEYDOWN);
                break;
            case SDL_FINGERDOWN: {
                // Always query SDL2's authoritative finger count so cancelled/overlay touches can NEVER drift active_fingers!
                int nf = SDL_GetNumTouchFingers(ev.tfinger.touchId);
                if (nf < 1) nf = 1;
                g_gfx.active_fingers = nf;
                int gx = 0, gy = 0;
                map_window_to_game(ev.tfinger.x * static_cast<float>(g_gfx.win_w),
                                   ev.tfinger.y * static_cast<float>(g_gfx.win_h), gx, gy);
                if (nf == 2 && !g_gfx.teleport_armed.load(std::memory_order_acquire)) {
                    // Two-finger tap -> guaranteed frame-paced Right Click!
                    set_pan_keys(false, false, false, false);
                    g_gfx.finger_dragging = true;
                    g_gfx.two_finger_fired = true;
                    schedule_click(1, g_gfx.down_game_x, g_gfx.down_game_y);
                } else if (nf == 1) {
                    g_gfx.down_game_x = gx;
                    g_gfx.down_game_y = gy;
                    g_gfx.last_game_x = gx;
                    g_gfx.last_game_y = gy;
                    g_gfx.finger_dragging = false;
                    g_gfx.two_finger_fired = false;
                    g_gfx.down_ticks = SDL_GetTicks();
                    // Move cursor immediately so hover highlights update on this frame
                    input_on_mouse_move(gx, gy);
                }
                break;
            }
            case SDL_FINGERMOTION: {
                if (g_gfx.two_finger_fired) break;
                int gx = 0, gy = 0;
                map_window_to_game(ev.tfinger.x * static_cast<float>(g_gfx.win_w),
                                   ev.tfinger.y * static_cast<float>(g_gfx.win_h), gx, gy);
                int dx_tot  = gx - g_gfx.down_game_x;
                int dy_tot  = gy - g_gfx.down_game_y;
                g_gfx.last_game_x = gx;
                g_gfx.last_game_y = gy;

                const bool force_pan = g_gfx.pan_mode.load(std::memory_order_acquire);
                const int thresh = force_pan ? 6 : 18;
                if (g_gfx.finger_dragging || (dx_tot * dx_tot + dy_tot * dy_tot) >= (thresh * thresh)) {
                    g_gfx.finger_dragging = true;
                    // Drag = smooth continuous camera pan (virtual camera joystick from touch-down anchor)
                    const int pan_dead = 10;
                    set_pan_keys(dx_tot > pan_dead, dx_tot < -pan_dead, dy_tot > pan_dead, dy_tot < -pan_dead);
                } else {
                    input_on_mouse_move(gx, gy);
                }
                break;
            }
            case SDL_FINGERUP: {
                int remaining = SDL_GetNumTouchFingers(ev.tfinger.touchId);
                if (remaining < 0) remaining = 0;
                int gx = 0, gy = 0;
                map_window_to_game(ev.tfinger.x * static_cast<float>(g_gfx.win_w),
                                   ev.tfinger.y * static_cast<float>(g_gfx.win_h), gx, gy);
                set_pan_keys(false, false, false, false);
                if (!g_gfx.finger_dragging && !g_gfx.two_finger_fired && remaining == 0) {
                    if (g_gfx.teleport_armed.load(std::memory_order_acquire)) {
                        // Tap-to-Teleport: hover target 2 frames so game computes exact 3D ground hit, then Shift+X!
                        input_on_mouse_move(gx, gy);
                        g_gfx.pending_tp_x = gx;
                        g_gfx.pending_tp_y = gy;
                        g_gfx.pending_tp_frame = g_frame_count;
                        g_gfx.pending_tp_stage = 1;
                    } else if (!g_gfx.pan_mode.load(std::memory_order_acquire)) {
                        int btn = g_gfx.rmb_mode.load(std::memory_order_acquire) ? 1 : 0;
                        schedule_click(btn, gx, gy);
                    }
                }
                g_gfx.active_fingers = remaining;
                if (remaining == 0) {
                    g_gfx.finger_dragging = false;
                    g_gfx.two_finger_fired = false;
                }
                break;
            }
            case SDL_MOUSEMOTION: {
                if (ev.motion.which != SDL_TOUCH_MOUSEID) {
                    int gx = 0, gy = 0;
                    map_window_to_game(static_cast<float>(ev.motion.x), static_cast<float>(ev.motion.y), gx, gy);
                    input_on_mouse_move(gx, gy);
                }
                break;
            }
            case SDL_MOUSEBUTTONDOWN:
            case SDL_MOUSEBUTTONUP: {
                if (ev.button.which != SDL_TOUCH_MOUSEID) {
                    int gx = 0, gy = 0;
                    map_window_to_game(static_cast<float>(ev.button.x), static_cast<float>(ev.button.y), gx, gy);
                    int b = (ev.button.button == SDL_BUTTON_RIGHT) ? 1 : ((ev.button.button == SDL_BUTTON_MIDDLE) ? 2 : 0);
                    if (b == 0 && ev.type == SDL_MOUSEBUTTONUP && g_gfx.teleport_armed.load(std::memory_order_acquire)) {
                        input_on_mouse_move(gx, gy);
                        g_gfx.pending_tp_x = gx;
                        g_gfx.pending_tp_y = gy;
                        g_gfx.pending_tp_frame = g_frame_count;
                        g_gfx.pending_tp_stage = 1;
                    } else {
                        input_on_mouse_button(b, ev.type == SDL_MOUSEBUTTONDOWN, gx, gy);
                    }
                }
                break;
            }
            case SDL_MOUSEWHEEL:
                input_on_mouse_wheel(ev.wheel.y);
                break;
            default:
                break;
        }
    }
#endif
}

void win32_DirectDrawCreate(Cpu& cpu) {
    uint32_t pp_dd = arg32(cpu, 1);
    uint32_t obj = com_create_object(g_gfx.vt_ddraw, &g_gfx, COM_DDRAW);
    if (pp_dd) cpu.wr32(pp_dd, obj);
    C2_LOGI("DirectDrawCreate() -> 0x%08X", obj);
    ret_stdcall(cpu, 3, 0);
}

} // namespace comm2
