#pragma once

#include "cpu/cpu.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>

#ifdef __ANDROID__
#include <android/log.h>
#define C2_LOGI(...) __android_log_print(ANDROID_LOG_INFO,  "COMM2", __VA_ARGS__)
#define C2_LOGW(...) __android_log_print(ANDROID_LOG_WARN,  "COMM2", __VA_ARGS__)
#define C2_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "COMM2", __VA_ARGS__)
#else
#define C2_LOGI(...) do { std::fprintf(stdout, "[COMM2][I] " __VA_ARGS__); std::fprintf(stdout, "\n"); std::fflush(stdout); } while (0)
#define C2_LOGW(...) do { std::fprintf(stdout, "[COMM2][W] " __VA_ARGS__); std::fprintf(stdout, "\n"); std::fflush(stdout); } while (0)
#define C2_LOGE(...) do { std::fprintf(stderr, "[COMM2][E] " __VA_ARGS__); std::fprintf(stderr, "\n"); std::fflush(stderr); } while (0)
#endif

namespace comm2 {

extern std::string g_game_dir;
extern std::string g_save_dir;
extern std::string g_cmdline;
extern bool        g_headless;
extern int         g_max_frames;
extern int         g_frame_count;
extern uint32_t    g_last_error;

// Stdcall argument / return helpers
C2_ALWAYS_INLINE uint32_t arg32(const Cpu& cpu, uint32_t idx) {
    return cpu.rd32(cpu.esp + 4u + idx * 4u);
}
C2_ALWAYS_INLINE int32_t argi32(const Cpu& cpu, uint32_t idx) {
    return static_cast<int32_t>(arg32(cpu, idx));
}
C2_ALWAYS_INLINE float argf32(const Cpu& cpu, uint32_t idx) {
    return cpu.rdf32(cpu.esp + 4u + idx * 4u);
}
C2_ALWAYS_INLINE void ret_stdcall(Cpu& cpu, uint32_t num_args, uint32_t retval = 0) {
    cpu.eax = retval;
    cpu.esp += 4u + num_args * 4u;
}
C2_ALWAYS_INLINE void ret_cdecl(Cpu& cpu, uint32_t retval = 0) {
    cpu.eax = retval;
    cpu.esp += 4u;
}

inline std::string read_guest_str(const Cpu& cpu, uint32_t addr, size_t max_len = 4096) {
    if (!addr) return {};
    std::string s;
    for (size_t i = 0; i < max_len; ++i) {
        char c = static_cast<char>(cpu.rd8(addr + static_cast<uint32_t>(i)));
        if (c == '\0') break;
        s.push_back(c);
    }
    return s;
}

inline uint32_t write_guest_str(Cpu& cpu, uint32_t addr, const char* src, uint32_t max_chars) {
    if (!addr || !max_chars) return 0;
    size_t len = src ? std::strlen(src) : 0;
    if (len >= max_chars) len = max_chars - 1;
    if (len > 0) {
        Guest::ensure_committed(addr, len + 1);
        std::memcpy(cpu.mem + addr, src, len);
    }
    cpu.wr8(addr + static_cast<uint32_t>(len), 0);
    return static_cast<uint32_t>(len);
}

inline uint32_t invoke_guest_stdcall(Cpu& cpu, uint32_t fn_va, std::initializer_list<uint32_t> args) {
    if (!fn_va) return 0;
    const uint32_t saved_ebx = cpu.ebx, saved_esi = cpu.esi, saved_edi = cpu.edi, saved_ebp = cpu.ebp;
    const uint32_t n = static_cast<uint32_t>(args.size());
    const uint32_t* ptrs = args.begin();
    for (int i = static_cast<int>(n) - 1; i >= 0; --i) {
        cpu.push32(ptrs[i]);
    }
    cpu.push32(0xDEADCAFEu);
    call_indirect(cpu, fn_va);
    uint32_t res = cpu.eax;
    cpu.ebx = saved_ebx; cpu.esi = saved_esi; cpu.edi = saved_edi; cpu.ebp = saved_ebp;
    return res;
}

// Guest COM object infrastructure
struct ComSlot {
    void*    impl = nullptr;
    uint32_t kind = 0;
    uint32_t ref_count = 1;
};

uint32_t com_create_vtable(const LiftedFn* methods, uint32_t count, const char* iface_name);
uint32_t com_create_object(uint32_t vtable_va, void* impl, uint32_t kind);
ComSlot* com_get_slot(const Cpu& cpu, uint32_t guest_obj_va);
void     com_destroy_slot(const Cpu& cpu, uint32_t guest_obj_va);

// Win32 Events (shared with DirectSoundNotify)
uint32_t win32_create_event(bool manual_reset, bool initial_state);
void     win32_signal_event(uint32_t handle);
void     win32_reset_event(uint32_t handle);
bool     win32_poll_event(uint32_t handle);
void     win32_close_event(uint32_t handle);

// Win32 Message Queue & Keyboard state
void win32_post_guest_msg(uint32_t msg, uint32_t wp, uint32_t lp);
void win32_set_vk_state(uint8_t vk, bool down);
bool win32_is_vk_down(uint8_t vk);
void win32_set_window_hwnd(uint32_t hwnd, uint32_t wndproc);
uint32_t win32_get_wndproc();

// VFS
void vfs_init(const std::string& game_dir, const std::string& save_dir);
std::string vfs_resolve_read(const std::string& win_path);
std::string vfs_resolve_write(const std::string& win_path);
bool vfs_close_handle(uint32_t h);

// Graphics / DirectDraw 1 + GLES3 RGB565
void gfx_init_subsystem();
void gfx_shutdown_subsystem();
void gfx_pump_events(Cpu& cpu, bool blocking);
void gfx_get_logical_size(int& w, int& h);
void gfx_gdi_bitblt(uint32_t dst_hdc, int dx, int dy, int w, int h,
                    uint32_t src_hdc, int sx, int sy);
void gfx_gdi_stretchblt(uint32_t dst_hdc, int dx, int dy, int dw, int dh,
                        uint32_t src_hdc, int sx, int sy, int sw, int sh);
void gfx_set_rmb_mode(bool rmb_mode);
void gfx_set_pan_mode(bool pan_mode);
void gfx_set_display_aspect(int mode); // 0=4:3, 1=16:9, 2=FULL (native device ratio, 1:1 square pixels)
void gfx_exec_cheat(int cmd);
uint32_t gfx_get_cheat_state();
void gfx_on_app_pause();
void gfx_on_app_resume();
void shim_cfg_get_width(Cpu& cpu);
void shim_cfg_get_height(Cpu& cpu);
void shim_cfg_get_size(Cpu& cpu);

// Input / DirectInput 7 + Win32 mouse/keyboard
void input_init_subsystem();
void input_on_mouse_move(int game_x, int game_y);
void input_on_mouse_delta(int dx, int dy);
void input_on_mouse_button(int button, bool down, int game_x, int game_y);
void input_on_mouse_wheel(int delta);
void input_on_key_sdl(int sdl_scancode, int sdl_keycode, bool down);
void input_inject_vk(uint8_t vk, uint8_t scancode, bool down);
void input_get_mouse_pos(int& x, int& y);
void input_set_mouse_pos(int x, int y);

// Audio / DirectSound 2D + IDirectSoundNotify
void audio_init_subsystem();
void audio_shutdown_subsystem();
void audio_set_paused(bool paused);

} // namespace comm2
