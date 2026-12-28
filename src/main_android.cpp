#include "win32/win32_common.hpp"
#include "lifted/comm2_decls.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#ifndef COMM2_HEADLESS_BUILD
#include <SDL.h>
#endif

#ifdef __ANDROID__
#include <jni.h>
#endif

#ifdef __ANDROID__
static std::atomic<bool> g_assets_ready{false};
#else
static std::atomic<bool> g_assets_ready{true};
#endif

#ifdef __ANDROID__
extern "C" {

JNIEXPORT void JNICALL
Java_com_comm2_port_Comm2Activity_nativeSetGameDir(JNIEnv* env, jclass, jstring path) {
    if (!path) return;
    const char* s = env->GetStringUTFChars(path, nullptr);
    if (s) {
        comm2::g_game_dir = s;
        comm2::g_save_dir = s;
        env->ReleaseStringUTFChars(path, s);
    }
}

JNIEXPORT void JNICALL
Java_com_comm2_port_Comm2Activity_nativeSetAssetsReady(JNIEnv*, jclass, jboolean ready) {
    g_assets_ready.store(ready != 0, std::memory_order_release);
}

JNIEXPORT void JNICALL
Java_com_comm2_port_Comm2Activity_nativeSetKey(JNIEnv*, jclass, jint vk, jint scancode, jboolean down) {
    comm2::input_inject_vk(static_cast<uint8_t>(vk & 0xFF),
                           static_cast<uint8_t>(scancode & 0xFF),
                           down != 0);
}

JNIEXPORT void JNICALL
Java_com_comm2_port_Comm2Activity_nativeSetRmbMode(JNIEnv*, jclass, jboolean enabled) {
    comm2::gfx_set_rmb_mode(enabled != 0);
}

JNIEXPORT void JNICALL
Java_com_comm2_port_Comm2Activity_nativeSetPanMode(JNIEnv*, jclass, jboolean enabled) {
    comm2::gfx_set_pan_mode(enabled != 0);
}

JNIEXPORT void JNICALL
Java_com_comm2_port_Comm2Activity_nativeSetDisplayAspect(JNIEnv*, jclass, jint mode) {
    comm2::gfx_set_display_aspect(static_cast<int>(mode));
}

JNIEXPORT void JNICALL
Java_com_comm2_port_Comm2Activity_nativeExecCheat(JNIEnv*, jclass, jint cmd) {
    comm2::gfx_exec_cheat(static_cast<int>(cmd));
}

JNIEXPORT jint JNICALL
Java_com_comm2_port_Comm2Activity_nativeGetCheatState(JNIEnv*, jclass) {
    return static_cast<jint>(comm2::gfx_get_cheat_state());
}

JNIEXPORT void JNICALL
Java_com_comm2_port_Comm2Activity_nativeClickAt(JNIEnv*, jclass, jint button, jint gx, jint gy) {
    comm2::input_on_mouse_move(gx, gy);
    comm2::input_on_mouse_button(button, true, gx, gy);
    comm2::input_on_mouse_button(button, false, gx, gy);
}

} // extern "C"
#endif

static bool load_pe_image(const std::string& exe_path) {
    std::ifstream f(exe_path, std::ios::binary | std::ios::ate);
    if (!f) {
        C2_LOGE("Failed to open PE image: %s", exe_path.c_str());
        return false;
    }
    const size_t fsize = static_cast<size_t>(f.tellg());
    f.seekg(0);
    std::vector<uint8_t> raw(fsize);
    if (!f.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(fsize))) {
        C2_LOGE("Failed to read PE image: %s", exe_path.c_str());
        return false;
    }
    if (raw.size() < 0x200 || raw[0] != 'M' || raw[1] != 'Z') {
        C2_LOGE("Invalid PE header in %s", exe_path.c_str());
        return false;
    }
    uint32_t pe_off = 0;
    std::memcpy(&pe_off, raw.data() + 0x3C, 4);
    uint16_t num_sec = 0, opt_sz = 0;
    std::memcpy(&num_sec, raw.data() + pe_off + 6, 2);
    std::memcpy(&opt_sz,  raw.data() + pe_off + 20, 2);
    uint32_t img_base = 0, sz_headers = 0;
    std::memcpy(&img_base,   raw.data() + pe_off + 24 + 28, 4);
    std::memcpy(&sz_headers, raw.data() + pe_off + 24 + 60, 4);

    comm2::Guest::ensure_committed(img_base, std::min<size_t>(sz_headers, raw.size()));
    std::memcpy(comm2::Guest::arena + img_base, raw.data(), std::min<size_t>(sz_headers, raw.size()));

    uint32_t sec_off = pe_off + 24 + opt_sz;
    for (uint16_t i = 0; i < num_sec; ++i) {
        const uint8_t* sh = raw.data() + sec_off + i * 40;
        uint32_t vsz = 0, vaddr = 0, rsz = 0, rptr = 0;
        std::memcpy(&vsz,   sh + 8,  4);
        std::memcpy(&vaddr, sh + 12, 4);
        std::memcpy(&rsz,   sh + 16, 4);
        std::memcpy(&rptr,  sh + 20, 4);
        const uint32_t va = img_base + vaddr;
        uint32_t span = std::max(vsz, rsz);
        comm2::Guest::ensure_committed(va, span);
        std::memset(comm2::Guest::arena + va, 0, span);
        if (rsz > 0 && rptr + rsz <= raw.size()) {
            std::memcpy(comm2::Guest::arena + va, raw.data() + rptr, rsz);
        }
        C2_LOGI("Mapped PE section #%u: VA=0x%08X VSize=0x%08X Raw=0x%08X", i, va, vsz, rsz);
    }
    return true;
}

static int run_comm2() {
    C2_LOGI("=== Commandos 2: Men of Courage Static-Recompiled Port Starting ===");
    C2_LOGI("Game dir: %s | Save dir: %s | Headless: %d",
            comm2::g_game_dir.c_str(), comm2::g_save_dir.c_str(), comm2::g_headless ? 1 : 0);

    if (!comm2::Guest::init(nullptr, 0)) {
        C2_LOGE("Guest::init() failed!");
        return 1;
    }

    comm2::vfs_init(comm2::g_game_dir, comm2::g_save_dir);
    std::string exe_path = comm2::vfs_resolve_read("comm2.exe");
    if (exe_path.empty()) {
        C2_LOGE("Could not find comm2.exe in %s", comm2::g_game_dir.c_str());
        return 2;
    }
    if (!load_pe_image(exe_path)) return 3;

    comm2::init_iat_thunks();
    comm2::gfx_init_subsystem();
    comm2::audio_init_subsystem();
    comm2::input_init_subsystem();

    uint32_t teb_va = 0;
    uint32_t stack_top = comm2::Guest::alloc_thread_stack(teb_va);

    comm2::Cpu cpu{};
    cpu.mem     = comm2::Guest::arena;
    cpu.esp     = stack_top - 0x40u;
    cpu.ebp     = cpu.esp;
    cpu.fs_base = teb_va;
    cpu.push32(0xDEADBEEFu);

    C2_LOGI("Jumping to lifted WinMainCRTStartup (0x008F7599) | ESP=0x%08X TEB=0x%08X", cpu.esp, teb_va);
    comm2::fn_008f7599(cpu);

    C2_LOGI("WinMainCRTStartup returned cleanly (exit_code=%d, frames=%d)", cpu.exit_code, comm2::g_frame_count);
    comm2::audio_shutdown_subsystem();
    comm2::gfx_shutdown_subsystem();
    return cpu.exit_code;
}

#ifdef COMM2_HEADLESS_BUILD
int main(int argc, char** argv) {
    comm2::g_headless = true;
    comm2::g_game_dir = ".";
    comm2::g_save_dir = ".";
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--game-dir") == 0 && i + 1 < argc) {
            comm2::g_game_dir = argv[++i];
            if (comm2::g_save_dir == ".") comm2::g_save_dir = comm2::g_game_dir;
        } else if (std::strcmp(argv[i], "--save-dir") == 0 && i + 1 < argc) {
            comm2::g_save_dir = argv[++i];
        } else if (std::strcmp(argv[i], "--max-frames") == 0 && i + 1 < argc) {
            comm2::g_max_frames = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--cmdline") == 0 && i + 1 < argc) {
            comm2::g_cmdline = argv[++i];
        }
    }
    return run_comm2();
}
#else
extern "C" int SDL_main(int argc, char* argv[]) {
    (void)argc; (void)argv;
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS) != 0) {
        C2_LOGE("SDL_Init failed: %s", SDL_GetError());
        return 1;
    }
    if (comm2::g_game_dir.empty()) {
#ifdef __ANDROID__
        const char* ext = SDL_AndroidGetExternalStoragePath();
        if (ext && ext[0]) {
            comm2::g_game_dir = ext;
            comm2::g_save_dir = ext;
        } else {
            comm2::g_game_dir = "/sdcard/Android/data/com.comm2.port/files";
            comm2::g_save_dir = comm2::g_game_dir;
        }
#else
        comm2::g_game_dir = ".";
        comm2::g_save_dir = ".";
#endif
    }
    while (!g_assets_ready.load(std::memory_order_acquire)) {
        SDL_PumpEvents();
        if (SDL_QuitRequested()) {
            SDL_Quit();
            return 0;
        }
        SDL_Delay(50);
    }
    int rc = run_comm2();
    SDL_Quit();
    return rc;
}
#endif
