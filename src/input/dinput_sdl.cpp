#include "win32/win32_common.hpp"
#include "lifted/comm2_decls.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <mutex>

#ifndef COMM2_HEADLESS_BUILD
#include <SDL.h>
#endif

namespace comm2 {

namespace {

enum InputComKind : uint32_t {
    COM_DI7      = 20,
    COM_DI_MOUSE = 22,
    COM_DI_JOY   = 23,
};

struct InputState {
    std::mutex mtx;
    int32_t  mouse_x = 320;
    int32_t  mouse_y = 240;
    int32_t  mouse_dx = 0;
    int32_t  mouse_dy = 0;
    int32_t  mouse_dz = 0;
    uint8_t  mouse_btn[4]{};

    uint32_t vt_di7 = 0;
    uint32_t vt_dev = 0;
};

InputState g_in;

uint8_t sdl_scancode_to_vk(int sc, int sym) {
#ifndef COMM2_HEADLESS_BUILD
    switch (sc) {
        case SDL_SCANCODE_ESCAPE: case SDL_SCANCODE_AC_BACK: return 0x1B;
        case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: return 0x0D;
        case SDL_SCANCODE_SPACE: return 0x20;
        case SDL_SCANCODE_TAB: return 0x09;
        case SDL_SCANCODE_BACKSPACE: return 0x08;
        case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT: return 0x10;
        case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_RCTRL: return 0x11;
        case SDL_SCANCODE_LALT: case SDL_SCANCODE_RALT: return 0x12;
        case SDL_SCANCODE_LEFT: return 0x25;
        case SDL_SCANCODE_UP: return 0x26;
        case SDL_SCANCODE_RIGHT: return 0x27;
        case SDL_SCANCODE_DOWN: return 0x28;
        case SDL_SCANCODE_DELETE: return 0x2E;
        case SDL_SCANCODE_F1: return 0x70; case SDL_SCANCODE_F2: return 0x71;
        case SDL_SCANCODE_F3: return 0x72; case SDL_SCANCODE_F4: return 0x73;
        case SDL_SCANCODE_F5: return 0x74; case SDL_SCANCODE_F6: return 0x75;
        case SDL_SCANCODE_F7: return 0x76; case SDL_SCANCODE_F8: return 0x77;
        case SDL_SCANCODE_F9: return 0x78; case SDL_SCANCODE_F10: return 0x79;
        case SDL_SCANCODE_F11: return 0x7A; case SDL_SCANCODE_F12: return 0x7B;
        default: break;
    }
    if (sym >= 'a' && sym <= 'z') return static_cast<uint8_t>(sym - 'a' + 'A');
    if (sym >= '0' && sym <= '9') return static_cast<uint8_t>(sym);
    if (sym >= 'A' && sym <= 'Z') return static_cast<uint8_t>(sym);
    return 0;
#else
    (void)sc; (void)sym; return 0;
#endif
}

void di_AddRef(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    ret_stdcall(cpu, 1, sl ? ++sl->ref_count : 1);
}
void di_Release(Cpu& cpu) {
    uint32_t obj = arg32(cpu, 0);
    ComSlot* sl = com_get_slot(cpu, obj);
    uint32_t rc = 0;
    if (sl && sl->ref_count > 0) {
        rc = --sl->ref_count;
        if (rc == 0) com_destroy_slot(cpu, obj);
    }
    ret_stdcall(cpu, 1, rc);
}
void di_ok_1(Cpu& cpu) { ret_stdcall(cpu, 1, 0); }
void di_ok_2(Cpu& cpu) { ret_stdcall(cpu, 2, 0); }
void di_ok_3(Cpu& cpu) { ret_stdcall(cpu, 3, 0); }
void di_ok_4(Cpu& cpu) { ret_stdcall(cpu, 4, 0); }
void di_ok_5(Cpu& cpu) { ret_stdcall(cpu, 5, 0); }

// IDirectInput7A:
//   0: QueryInterface, 1: AddRef, 2: Release,
//   3: CreateDevice (+0x0c), 4: EnumDevices (+0x10), 5: GetDeviceStatus (+0x14),
//   6: RunControlPanel (+0x18), 7: Initialize (+0x1c), 8: FindDevice (+0x20),
//   9: CreateDeviceEx (+0x24) -> called by Commandos 2 FUN_00410730!
void di7_CreateDevice(Cpu& cpu) {
    uint32_t guid_va = arg32(cpu, 1), pp_dev = arg32(cpu, 2);
    uint32_t g0 = guid_va ? cpu.rd32(guid_va) : 0;
    uint32_t kind = (g0 == 0x6F1D2B60u) ? COM_DI_MOUSE : COM_DI_JOY;
    uint32_t obj = com_create_object(g_in.vt_dev, &g_in, kind);
    if (pp_dev) cpu.wr32(pp_dev, obj);
    C2_LOGI("IDirectInput7A::CreateDevice(kind=%u) -> 0x%08X", kind, obj);
    ret_stdcall(cpu, 4, 0);
}

void di7_CreateDeviceEx(Cpu& cpu) {
    // (this, rguid, riid, lplpDirectInputDevice, pUnkOuter) -> 5 args!
    uint32_t guid_va = arg32(cpu, 1), pp_dev = arg32(cpu, 3);
    uint32_t g0 = guid_va ? cpu.rd32(guid_va) : 0;
    uint32_t kind = (g0 == 0x6F1D2B60u) ? COM_DI_MOUSE : COM_DI_JOY;
    uint32_t obj = com_create_object(g_in.vt_dev, &g_in, kind);
    if (pp_dev) cpu.wr32(pp_dev, obj);
    C2_LOGI("IDirectInput7A::CreateDeviceEx(kind=%u) -> 0x%08X", kind, obj);
    ret_stdcall(cpu, 5, 0);
}

void di7_EnumDevices(Cpu& cpu) {
    // No external joystick attached -> return DI_OK cleanly so Commandos 2 uses Mouse + Keyboard
    ret_stdcall(cpu, 5, 0);
}

// IDirectInputDevice7A (28 slots)
void did_QueryInterface(Cpu& cpu) {
    uint32_t self = arg32(cpu, 0), ppv = arg32(cpu, 2);
    if (auto* sl = com_get_slot(cpu, self)) sl->ref_count++;
    if (ppv) cpu.wr32(ppv, self);
    ret_stdcall(cpu, 3, 0);
}

void did_GetCapabilities(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t caps = arg32(cpu, 1);
    if (caps) {
        Guest::ensure_committed(caps, 0x2C);
        std::memset(cpu.mem + caps + 4, 0, 0x28);
        if (sl && sl->kind == COM_DI_MOUSE) {
            cpu.wr32(caps + 4,  0x00000001u); // DIDC_ATTACHED
            cpu.wr32(caps + 8,  0x00000102u); // DIDEVTYPE_MOUSE
            cpu.wr32(caps + 12, 3);
            cpu.wr32(caps + 16, 3);
        }
    }
    ret_stdcall(cpu, 2, 0);
}

void did_GetDeviceState(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t cb_data = arg32(cpu, 1), data_va = arg32(cpu, 2);
    if (!data_va || cb_data == 0) { ret_stdcall(cpu, 3, 0); return; }
    Guest::ensure_committed(data_va, cb_data);
    std::memset(cpu.mem + data_va, 0, cb_data);

    std::lock_guard<std::mutex> lock(g_in.mtx);
    if (sl && sl->kind == COM_DI_MOUSE && cb_data >= 16) {
        cpu.wr32(data_va + 0, static_cast<uint32_t>(g_in.mouse_dx));
        cpu.wr32(data_va + 4, static_cast<uint32_t>(g_in.mouse_dy));
        cpu.wr32(data_va + 8, static_cast<uint32_t>(g_in.mouse_dz));
        for (int i = 0; i < 4; ++i) cpu.mem[data_va + 12 + i] = g_in.mouse_btn[i];
        g_in.mouse_dx = 0;
        g_in.mouse_dy = 0;
        g_in.mouse_dz = 0;
    }
    ret_stdcall(cpu, 3, 0);
}

void did_GetDeviceData(Cpu& cpu) {
    uint32_t p_inout = arg32(cpu, 3);
    if (p_inout) cpu.wr32(p_inout, 0);
    ret_stdcall(cpu, 5, 0);
}

} // namespace

void input_init_subsystem() {
    LiftedFn di7[10] = {
        &di_ok_3,            // 0: QueryInterface
        &di_AddRef,          // 1: AddRef
        &di_Release,         // 2: Release
        &di7_CreateDevice,   // 3: CreateDevice (+0x0c)
        &di7_EnumDevices,    // 4: EnumDevices (+0x10)
        &di_ok_2,            // 5: GetDeviceStatus (+0x14)
        &di_ok_3,            // 6: RunControlPanel (+0x18)
        &di_ok_3,            // 7: Initialize (+0x1c)
        &di_ok_4,            // 8: FindDevice (+0x20)
        &di7_CreateDeviceEx, // 9: CreateDeviceEx (+0x24)
    };
    g_in.vt_di7 = com_create_vtable(di7, 10, "IDirectInput7A");

    LiftedFn dev[28];
    for (auto& f : dev) f = &di_ok_1;
    dev[0]  = &did_QueryInterface;
    dev[1]  = &di_AddRef;
    dev[2]  = &di_Release;
    dev[3]  = &did_GetCapabilities;
    dev[4]  = &di_ok_4; // EnumObjects
    dev[5]  = &di_ok_3; // GetProperty
    dev[6]  = &di_ok_3; // SetProperty
    dev[7]  = &di_ok_1; // Acquire (+0x1c)
    dev[8]  = &di_ok_1; // Unacquire (+0x20)
    dev[9]  = &did_GetDeviceState; // (+0x24)
    dev[10] = &did_GetDeviceData;  // (+0x28)
    dev[11] = &di_ok_2; // SetDataFormat (+0x2c)
    dev[12] = &di_ok_2; // SetEventNotification (+0x30)
    dev[13] = &di_ok_3; // SetCooperativeLevel (+0x34)
    dev[14] = &di_ok_4; // GetObjectInfo
    dev[15] = &di_ok_2; // GetDeviceInfo
    dev[16] = &di_ok_3; // RunControlPanel
    dev[17] = &di_ok_4; // Initialize
    dev[25] = &di_ok_1; // Poll (+0x64)
    g_in.vt_dev = com_create_vtable(dev, 28, "IDirectInputDevice7A");
}

void win32_DirectInputCreateEx(Cpu& cpu) {
    // DirectInputCreateEx(hinst, dwVersion, riidltf, ppvOut, punkOuter) -> 5 args!
    uint32_t pp_di = arg32(cpu, 3);
    uint32_t obj = com_create_object(g_in.vt_di7, &g_in, COM_DI7);
    if (pp_di) cpu.wr32(pp_di, obj);
    C2_LOGI("DirectInputCreateEx() -> 0x%08X", obj);
    ret_stdcall(cpu, 5, 0);
}

void input_on_mouse_move(int game_x, int game_y) {
    {
        std::lock_guard<std::mutex> lock(g_in.mtx);
        g_in.mouse_dx += (game_x - g_in.mouse_x);
        g_in.mouse_dy += (game_y - g_in.mouse_y);
        g_in.mouse_x = game_x;
        g_in.mouse_y = game_y;
    }
    uint32_t lp = (static_cast<uint32_t>(game_y & 0xFFFF) << 16) | static_cast<uint32_t>(game_x & 0xFFFF);
    win32_post_guest_msg(0x0200u, 0, lp); // WM_MOUSEMOVE
}

void input_on_mouse_delta(int dx, int dy) {
    std::lock_guard<std::mutex> lock(g_in.mtx);
    g_in.mouse_dx += dx;
    g_in.mouse_dy += dy;
}

void input_on_mouse_button(int button, bool down, int game_x, int game_y) {
    {
        std::lock_guard<std::mutex> lock(g_in.mtx);
        g_in.mouse_x = game_x;
        g_in.mouse_y = game_y;
        if (button >= 0 && button < 4) g_in.mouse_btn[button] = down ? 0x80u : 0x00u;
    }
    uint32_t lp = (static_cast<uint32_t>(game_y & 0xFFFF) << 16) | static_cast<uint32_t>(game_x & 0xFFFF);
    uint32_t msg = 0, wp = 0;
    if (button == 0) {
        win32_set_vk_state(0x01, down); // VK_LBUTTON
        msg = down ? 0x0201u : 0x0202u; // WM_LBUTTONDOWN/UP
        wp  = down ? 0x0001u : 0u;
    } else if (button == 1) {
        win32_set_vk_state(0x02, down); // VK_RBUTTON
        msg = down ? 0x0204u : 0x0205u; // WM_RBUTTONDOWN/UP
        wp  = down ? 0x0002u : 0u;
    } else if (button == 2) {
        win32_set_vk_state(0x04, down); // VK_MBUTTON
        msg = down ? 0x0207u : 0x0208u; // WM_MBUTTONDOWN/UP
        wp  = down ? 0x0010u : 0u;
    }
    if (msg) win32_post_guest_msg(msg, wp, lp);
}

void input_on_mouse_wheel(int delta) {
    {
        std::lock_guard<std::mutex> lock(g_in.mtx);
        g_in.mouse_dz += delta * 120;
    }
    int mx = 0, my = 0;
    input_get_mouse_pos(mx, my);
    uint32_t wp = (static_cast<uint32_t>(static_cast<int16_t>(delta * 120)) << 16);
    uint32_t lp = (static_cast<uint32_t>(my & 0xFFFF) << 16) | static_cast<uint32_t>(mx & 0xFFFF);
    win32_post_guest_msg(0x020Au, wp, lp); // WM_MOUSEWHEEL
}

void input_on_key_sdl(int sdl_scancode, int sdl_keycode, bool down) {
    uint8_t vk = sdl_scancode_to_vk(sdl_scancode, sdl_keycode);
    if (!vk) return;
    input_inject_vk(vk, static_cast<uint8_t>(sdl_scancode & 0xFF), down);
}

void input_inject_vk(uint8_t vk, uint8_t scancode, bool down) {
    if (!vk) return;
    win32_set_vk_state(vk, down);
    uint32_t lp = (static_cast<uint32_t>(scancode) << 16) | 1u;
    if (vk == 0x25 || vk == 0x26 || vk == 0x27 || vk == 0x28 || vk == 0x2E) {
        lp |= 0x01000000u; // Extended key flag for arrow keys / Delete
    }
    if (!down) lp |= 0xC0000000u;
    win32_post_guest_msg(down ? 0x0100u : 0x0101u, vk, lp);
    if (down && ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z') || vk == 0x20 || vk == 0x0D || vk == 0x08)) {
        win32_post_guest_msg(0x0102u, vk, lp); // WM_CHAR
    }
}

void input_get_mouse_pos(int& x, int& y) {
    std::lock_guard<std::mutex> lock(g_in.mtx);
    x = g_in.mouse_x;
    y = g_in.mouse_y;
}

void input_set_mouse_pos(int x, int y) {
    std::lock_guard<std::mutex> lock(g_in.mtx);
    g_in.mouse_x = x;
    g_in.mouse_y = y;
}

} // namespace comm2
