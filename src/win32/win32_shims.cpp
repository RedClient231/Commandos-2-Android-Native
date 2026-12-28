#include "win32/win32_common.hpp"
#include "lifted/comm2_decls.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace comm2 {

std::string g_game_dir;
std::string g_save_dir;
std::string g_cmdline = "comm2.exe";
bool        g_headless = false;
int         g_max_frames = 0;
int         g_frame_count = 0;
uint32_t    g_last_error = 0;

namespace {

using SteadyClock = std::chrono::steady_clock;
const auto g_start_time = SteadyClock::now();

uint32_t g_cmdline_guest_va = 0;
uint32_t g_env_a_guest_va   = 0;
uint32_t g_env_w_guest_va   = 0;

constexpr uint32_t HMOD_MAIN   = 0x00400000u;
constexpr uint32_t HMOD_USER32 = 0x7D000004u;

// COM object registry
std::mutex g_com_mtx;
std::vector<ComSlot> g_com_slots(1);

// Window & Win32 message queue
struct GuestMsg {
    uint32_t hwnd;
    uint32_t message;
    uint32_t wParam;
    uint32_t lParam;
    uint32_t time;
    int32_t  pt_x;
    int32_t  pt_y;
};
static_assert(sizeof(GuestMsg) == 28, "MSG size must be 28");

std::mutex g_msg_mtx;
std::deque<GuestMsg> g_msg_queue;
std::unordered_map<std::string, uint32_t> g_wndclasses;
uint32_t g_main_hwnd    = 0x00030001u;
uint32_t g_main_wndproc = 0;
uint32_t g_win_style    = 0x80000000u;
uint32_t g_capture_hwnd = 0;

// Real keyboard VK state (updated by SDL + Android tactical overlay)
std::atomic<uint8_t> g_vk_state[256];

// Critical sections
std::mutex g_cs_table_mtx;
std::unordered_map<uint32_t, std::recursive_mutex*> g_cs_map;

// Win32 Events (for DirectSoundNotify + MsgWaitForMultipleObjects)
struct WinEvent {
    bool manual_reset = false;
    bool signaled = false;
};
std::mutex g_ev_mtx;
std::unordered_map<uint32_t, WinEvent> g_events;
uint32_t g_next_ev_handle = 0x00040000u;

// Real Guest Threads (for .Y64 background tile loader CreateThread/ResumeThread/SuspendThread/TerminateThread)
struct GuestThreadObj {
    std::mutex mtx;
    std::condition_variable cv;
    std::atomic<bool> suspended{false};
    std::atomic<bool> terminated{false};
    std::atomic<bool> parked{false};
    std::atomic<bool> exited{false};
    bool started = false;
    uint32_t tid = 0;
    std::jmp_buf exit_jmp{};
    bool has_jmp = false;
    std::thread thr;
};
std::mutex g_thr_mtx;
std::unordered_map<uint32_t, std::shared_ptr<GuestThreadObj>> g_threads;
uint32_t g_next_thr_handle = 0x00048000u;
std::atomic<uint32_t> g_next_tid{2};
thread_local uint32_t g_cur_tid = 1;
thread_local GuestThreadObj* g_cur_thread_obj = nullptr;
thread_local int g_cur_cs_depth = 0;

// Cooperatively enforce SuspendThread / TerminateThread on guest worker threads ONLY when no
// guest critical section is held (g_cur_cs_depth == 0), preventing both UAF crashes and deadlocks!
void check_guest_thread_control() {
    GuestThreadObj* obj = g_cur_thread_obj;
    if (!obj || g_cur_cs_depth > 0) return;
    if (obj->terminated.load(std::memory_order_acquire)) {
        if (obj->has_jmp) std::longjmp(obj->exit_jmp, 1);
    }
    if (obj->suspended.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lk(obj->mtx);
        obj->parked.store(true, std::memory_order_release);
        obj->cv.notify_all();
        obj->cv.wait(lk, [&]() {
            return !obj->suspended.load(std::memory_order_acquire) ||
                    obj->terminated.load(std::memory_order_acquire);
        });
        obj->parked.store(false, std::memory_order_release);
        if (obj->terminated.load(std::memory_order_acquire) && obj->has_jmp) {
            lk.unlock();
            std::longjmp(obj->exit_jmp, 1);
        }
    }
}

// Per-thread TLS (64 slots)
std::atomic<uint32_t> g_tls_alloc_mask{0};
thread_local uint32_t g_tls_slots[64] = {};

// Clipboard text buffer
std::mutex g_clip_mtx;
uint32_t g_clip_guest_va = 0;

// GDI handles
uint32_t g_next_gdi_handle = 0x00058000u;

uint32_t ensure_cmdline_va() {
    if (!g_cmdline_guest_va) {
        g_cmdline_guest_va = Guest::heap_alloc(g_cmdline.size() + 4, true);
        std::memcpy(Guest::arena + g_cmdline_guest_va, g_cmdline.c_str(), g_cmdline.size() + 1);
    }
    return g_cmdline_guest_va;
}
uint32_t ensure_env_a_va() {
    if (!g_env_a_guest_va) {
        const char env[] = "OS=Windows_NT\0PATH=C:\\\0";
        g_env_a_guest_va = Guest::heap_alloc(sizeof(env) + 4, true);
        std::memcpy(Guest::arena + g_env_a_guest_va, env, sizeof(env));
    }
    return g_env_a_guest_va;
}
uint32_t ensure_env_w_va() {
    if (!g_env_w_guest_va) {
        g_env_w_guest_va = Guest::heap_alloc(64, true);
        const char env[] = "OS=Windows_NT";
        for (size_t i = 0; env[i]; ++i) {
            uint16_t ch = static_cast<uint8_t>(env[i]);
            std::memcpy(Guest::arena + g_env_w_guest_va + i * 2, &ch, 2);
        }
    }
    return g_env_w_guest_va;
}

} // namespace

// -----------------------------------------------------------------------------
// Cutscene skip shim (FUN_00913590: DirectShow AMMultiMediaStream .pop open)
// -----------------------------------------------------------------------------
void shim_skip_cutscene(Cpu& cpu) {
    C2_LOGI("Skipping DirectShow .pop cutscene cleanly (FUN_00913590 -> 1)");
    // __thiscall (0 stack args), returns bool true (1 = error/skip)
    cpu.eax = 1u;
    cpu.esp += 4u;
}

// -----------------------------------------------------------------------------
// COM Object Helpers
// -----------------------------------------------------------------------------
uint32_t com_create_vtable(const LiftedFn* methods, uint32_t count, const char* iface_name) {
    uint32_t vt = Guest::com_alloc(count * 4u);
    for (uint32_t i = 0; i < count; ++i) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%s::slot_%u", iface_name ? iface_name : "COM", i);
        uint32_t t = register_thunk(methods[i], buf);
        std::memcpy(Guest::arena + vt + i * 4u, &t, 4);
    }
    return vt;
}

static std::vector<std::pair<uint32_t, uint32_t>> g_com_free_slots;

uint32_t com_create_object(uint32_t vtable_va, void* impl, uint32_t kind) {
    std::lock_guard<std::mutex> lock(g_com_mtx);
    uint32_t id = 0;
    uint32_t obj = 0;
    if (!g_com_free_slots.empty()) {
        id = g_com_free_slots.back().first;
        obj = g_com_free_slots.back().second;
        g_com_free_slots.pop_back();
        g_com_slots[id] = ComSlot{impl, kind, 1};
    } else {
        id = static_cast<uint32_t>(g_com_slots.size());
        g_com_slots.push_back(ComSlot{impl, kind, 1});
        obj = Guest::com_alloc(16);
    }
    std::memcpy(Guest::arena + obj + 0, &vtable_va, 4);
    std::memcpy(Guest::arena + obj + 4, &id, 4);
    uint32_t rc = 1;
    std::memcpy(Guest::arena + obj + 8, &rc, 4);
    std::memcpy(Guest::arena + obj + 12, &kind, 4);
    return obj;
}

ComSlot* com_get_slot(const Cpu& cpu, uint32_t guest_obj_va) {
    if (guest_obj_va < Guest::ComBase || guest_obj_va >= Guest::ThunkBase) return nullptr;
    uint32_t id = cpu.rd32(guest_obj_va + 4u);
    std::lock_guard<std::mutex> lock(g_com_mtx);
    if (id == 0 || id >= g_com_slots.size()) return nullptr;
    return &g_com_slots[id];
}

void com_destroy_slot(const Cpu& cpu, uint32_t guest_obj_va) {
    if (guest_obj_va < Guest::ComBase || guest_obj_va >= Guest::ThunkBase) return;
    uint32_t id = cpu.rd32(guest_obj_va + 4u);
    std::lock_guard<std::mutex> lock(g_com_mtx);
    if (id > 0 && id < g_com_slots.size() && g_com_slots[id].impl != nullptr) {
        g_com_slots[id].impl = nullptr;
        g_com_slots[id].ref_count = 0;
        g_com_free_slots.emplace_back(id, guest_obj_va);
    }
}

// -----------------------------------------------------------------------------
// Win32 Events & Keyboard Helpers
// -----------------------------------------------------------------------------
uint32_t win32_create_event(bool manual_reset, bool initial_state) {
    std::lock_guard<std::mutex> lock(g_ev_mtx);
    uint32_t h = g_next_ev_handle++;
    g_events[h] = WinEvent{manual_reset, initial_state};
    return h;
}
void win32_signal_event(uint32_t handle) {
    std::lock_guard<std::mutex> lock(g_ev_mtx);
    auto it = g_events.find(handle);
    if (it != g_events.end()) it->second.signaled = true;
}
void win32_reset_event(uint32_t handle) {
    std::lock_guard<std::mutex> lock(g_ev_mtx);
    auto it = g_events.find(handle);
    if (it != g_events.end()) it->second.signaled = false;
}
bool win32_poll_event(uint32_t handle) {
    std::lock_guard<std::mutex> lock(g_ev_mtx);
    auto it = g_events.find(handle);
    if (it == g_events.end() || !it->second.signaled) return false;
    if (!it->second.manual_reset) it->second.signaled = false;
    return true;
}
void win32_close_event(uint32_t handle) {
    std::lock_guard<std::mutex> lock(g_ev_mtx);
    g_events.erase(handle);
}

void win32_set_vk_state(uint8_t vk, bool down) {
    g_vk_state[vk].store(down ? 1u : 0u, std::memory_order_release);
}
bool win32_is_vk_down(uint8_t vk) {
    return g_vk_state[vk].load(std::memory_order_acquire) != 0;
}
void win32_set_window_hwnd(uint32_t hwnd, uint32_t wndproc) {
    g_main_hwnd = hwnd;
    if (wndproc) g_main_wndproc = wndproc;
}
uint32_t win32_get_wndproc() { return g_main_wndproc; }

void win32_post_guest_msg(uint32_t msg, uint32_t wp, uint32_t lp) {
    int mx = 0, my = 0;
    input_get_mouse_pos(mx, my);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - g_start_time).count();
    std::lock_guard<std::mutex> lock(g_msg_mtx);
    g_msg_queue.push_back(GuestMsg{g_main_hwnd, msg, wp, lp, static_cast<uint32_t>(ms), mx, my});
}

// -----------------------------------------------------------------------------
// KERNEL32 Shims
// -----------------------------------------------------------------------------
void win32_CloseHandle(Cpu& cpu) {
    uint32_t h = arg32(cpu, 0);
    if (!vfs_close_handle(h)) {
        win32_close_event(h);
        std::lock_guard<std::mutex> lock(g_thr_mtx);
        auto it = g_threads.find(h);
        if (it != g_threads.end()) {
            if (it->second->thr.joinable()) it->second->thr.detach();
            g_threads.erase(it);
        }
    }
    ret_stdcall(cpu, 1, 1);
}

void win32_GetVersion(Cpu& cpu) { ret_stdcall(cpu, 0, 0x08930005u); }
void win32_GetVersionExA(Cpu& cpu) {
    uint32_t p = arg32(cpu, 0);
    if (p) {
        cpu.wr32(p + 4, 5); cpu.wr32(p + 8, 0); cpu.wr32(p + 12, 2195);
        cpu.wr32(p + 16, 2); cpu.wr8(p + 20, 0);
    }
    ret_stdcall(cpu, 1, 1);
}

void win32_VirtualAlloc(Cpu& cpu) {
    uint32_t addr = arg32(cpu, 0), sz = arg32(cpu, 1), type = arg32(cpu, 2);
    if (addr && !(type & 0x2000u) && (type & 0x1000u) && addr >= Guest::HeapStart && addr < Guest::HeapEnd) {
        Guest::ensure_committed(addr, sz);
        ret_stdcall(cpu, 4, addr);
        return;
    }
    ret_stdcall(cpu, 4, Guest::virtual_alloc(addr, sz));
}
void win32_VirtualFree(Cpu& cpu) {
    if (arg32(cpu, 2) & 0x8000u) Guest::virtual_free(arg32(cpu, 0));
    ret_stdcall(cpu, 3, 1);
}

void win32_HeapCreate(Cpu& cpu)  { ret_stdcall(cpu, 3, 0x00060001u); }
void win32_HeapDestroy(Cpu& cpu) { ret_stdcall(cpu, 1, 1); }
void win32_HeapAlloc(Cpu& cpu)   { ret_stdcall(cpu, 3, Guest::heap_alloc(arg32(cpu, 2), (arg32(cpu, 1) & 8u) != 0)); }
void win32_HeapReAlloc(Cpu& cpu) { ret_stdcall(cpu, 4, Guest::heap_realloc(arg32(cpu, 2), arg32(cpu, 3), (arg32(cpu, 1) & 8u) != 0)); }
void win32_HeapFree(Cpu& cpu)    { Guest::heap_free(arg32(cpu, 2)); ret_stdcall(cpu, 3, 1); }
void win32_HeapSize(Cpu& cpu)    { ret_stdcall(cpu, 3, static_cast<uint32_t>(Guest::heap_size(arg32(cpu, 2)))); }

void win32_GlobalAlloc(Cpu& cpu)  { ret_stdcall(cpu, 2, Guest::heap_alloc(arg32(cpu, 1), (arg32(cpu, 0) & 0x40u) != 0)); }
void win32_GlobalLock(Cpu& cpu)   { ret_stdcall(cpu, 1, arg32(cpu, 0)); }
void win32_GlobalUnlock(Cpu& cpu) { ret_stdcall(cpu, 1, 1); }
void win32_LocalFree(Cpu& cpu)    { Guest::heap_free(arg32(cpu, 0)); ret_stdcall(cpu, 1, 0); }

void win32_GetTickCount(Cpu& cpu) {
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - g_start_time).count();
    ret_stdcall(cpu, 0, static_cast<uint32_t>(ms));
}
void win32_QueryPerformanceFrequency(Cpu& cpu) {
    uint32_t p = arg32(cpu, 0);
    if (p) cpu.wr64(p, 1000000ULL);
    ret_stdcall(cpu, 1, 1);
}
void win32_QueryPerformanceCounter(Cpu& cpu) {
    uint32_t p = arg32(cpu, 0);
    if (p) {
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(SteadyClock::now() - g_start_time).count();
        cpu.wr64(p, static_cast<uint64_t>(us));
    }
    ret_stdcall(cpu, 1, 1);
}
void win32_Sleep(Cpu& cpu) {
    uint32_t ms = arg32(cpu, 0);
    check_guest_thread_control();
    if (ms > 0) {
        uint32_t dur = std::min(ms, 200u);
        if (GuestThreadObj* obj = g_cur_thread_obj) {
            std::unique_lock<std::mutex> lk(obj->mtx);
            obj->cv.wait_for(lk, std::chrono::milliseconds(dur), [&]() {
                return obj->terminated.load(std::memory_order_acquire) ||
                       obj->suspended.load(std::memory_order_acquire);
            });
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(dur));
        }
    }
    check_guest_thread_control();
    ret_stdcall(cpu, 1, 0);
}
void win32_SleepEx(Cpu& cpu) {
    uint32_t ms = arg32(cpu, 0);
    check_guest_thread_control();
    if (ms > 0) {
        uint32_t dur = std::min(ms, 200u);
        if (GuestThreadObj* obj = g_cur_thread_obj) {
            std::unique_lock<std::mutex> lk(obj->mtx);
            obj->cv.wait_for(lk, std::chrono::milliseconds(dur), [&]() {
                return obj->terminated.load(std::memory_order_acquire) ||
                       obj->suspended.load(std::memory_order_acquire);
            });
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(dur));
        }
    }
    check_guest_thread_control();
    ret_stdcall(cpu, 2, 0);
}

void win32_GetLocalTime(Cpu& cpu) {
    uint32_t p = arg32(cpu, 0);
    if (p) {
        std::time_t now = std::time(nullptr);
        std::tm tm_val{};
#ifdef _WIN32
        localtime_s(&tm_val, &now);
#else
        localtime_r(&now, &tm_val);
#endif
        cpu.wr16(p + 0,  static_cast<uint16_t>(tm_val.tm_year + 1900));
        cpu.wr16(p + 2,  static_cast<uint16_t>(tm_val.tm_mon + 1));
        cpu.wr16(p + 4,  static_cast<uint16_t>(tm_val.tm_wday));
        cpu.wr16(p + 6,  static_cast<uint16_t>(tm_val.tm_mday));
        cpu.wr16(p + 8,  static_cast<uint16_t>(tm_val.tm_hour));
        cpu.wr16(p + 10, static_cast<uint16_t>(tm_val.tm_min));
        cpu.wr16(p + 12, static_cast<uint16_t>(tm_val.tm_sec));
        cpu.wr16(p + 14, 0);
    }
    ret_stdcall(cpu, 1, 0);
}
void win32_GetTimeZoneInformation(Cpu& cpu) {
    uint32_t p = arg32(cpu, 0);
    if (p) { Guest::ensure_committed(p, 172); std::memset(cpu.mem + p, 0, 172); }
    ret_stdcall(cpu, 1, 0);
}

// Threading & Sync
void win32_InitializeCriticalSection(Cpu& cpu) {
    uint32_t p = arg32(cpu, 0);
    std::lock_guard<std::mutex> lock(g_cs_table_mtx);
    if (g_cs_map.find(p) == g_cs_map.end()) g_cs_map[p] = new std::recursive_mutex();
    ret_stdcall(cpu, 1, 0);
}
void win32_DeleteCriticalSection(Cpu& cpu) {
    uint32_t p = arg32(cpu, 0);
    std::lock_guard<std::mutex> lock(g_cs_table_mtx);
    auto it = g_cs_map.find(p);
    if (it != g_cs_map.end()) { delete it->second; g_cs_map.erase(it); }
    ret_stdcall(cpu, 1, 0);
}
void win32_EnterCriticalSection(Cpu& cpu) {
    check_guest_thread_control();
    uint32_t p = arg32(cpu, 0);
    std::recursive_mutex* m = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_cs_table_mtx);
        auto& ref = g_cs_map[p];
        if (!ref) ref = new std::recursive_mutex();
        m = ref;
    }
    m->lock();
    g_cur_cs_depth++;
    ret_stdcall(cpu, 1, 0);
}
void win32_LeaveCriticalSection(Cpu& cpu) {
    uint32_t p = arg32(cpu, 0);
    std::recursive_mutex* m = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_cs_table_mtx);
        auto it = g_cs_map.find(p);
        if (it != g_cs_map.end()) m = it->second;
    }
    if (m) {
        m->unlock();
        if (g_cur_cs_depth > 0) g_cur_cs_depth--;
    }
    check_guest_thread_control();
    ret_stdcall(cpu, 1, 0);
}
void win32_InterlockedIncrement(Cpu& cpu) {
    uint32_t p = arg32(cpu, 0);
    auto* ptr = reinterpret_cast<std::atomic<int32_t>*>(Guest::arena + p);
    int32_t v = ptr->fetch_add(1, std::memory_order_acq_rel) + 1;
    ret_stdcall(cpu, 1, static_cast<uint32_t>(v));
}
void win32_InterlockedDecrement(Cpu& cpu) {
    uint32_t p = arg32(cpu, 0);
    auto* ptr = reinterpret_cast<std::atomic<int32_t>*>(Guest::arena + p);
    int32_t v = ptr->fetch_sub(1, std::memory_order_acq_rel) - 1;
    ret_stdcall(cpu, 1, static_cast<uint32_t>(v));
}

void win32_CreateMutexA(Cpu& cpu)  { g_last_error = 0; ret_stdcall(cpu, 3, 0x0004F001u); }
void win32_ReleaseMutex(Cpu& cpu)  { ret_stdcall(cpu, 1, 1); }
void win32_CreateEventA(Cpu& cpu) {
    bool manual = arg32(cpu, 1) != 0;
    bool init_s = arg32(cpu, 2) != 0;
    g_last_error = 0;
    ret_stdcall(cpu, 4, win32_create_event(manual, init_s));
}
void win32_WaitForSingleObject(Cpu& cpu) {
    uint32_t h = arg32(cpu, 0), ms = arg32(cpu, 1);
    // Support waiting on a guest thread handle
    {
        std::shared_ptr<GuestThreadObj> tobj;
        {
            std::lock_guard<std::mutex> lock(g_thr_mtx);
            auto it = g_threads.find(h);
            if (it != g_threads.end()) tobj = it->second;
        }
        if (tobj) {
            std::unique_lock<std::mutex> lk(tobj->mtx);
            if (ms == 0xFFFFFFFFu) {
                tobj->cv.wait(lk, [&]() { return tobj->exited.load(std::memory_order_acquire); });
                ret_stdcall(cpu, 2, 0);
            } else {
                bool done = tobj->cv.wait_for(lk, std::chrono::milliseconds(ms), [&]() {
                    return tobj->exited.load(std::memory_order_acquire);
                });
                ret_stdcall(cpu, 2, done ? 0u : 0x102u);
            }
            return;
        }
    }
    if (win32_poll_event(h)) { ret_stdcall(cpu, 2, 0); return; }
    if (ms == 0) { ret_stdcall(cpu, 2, 0x102u); return; } // WAIT_TIMEOUT
    auto deadline = SteadyClock::now() + std::chrono::milliseconds(std::min(ms, 50u));
    while (SteadyClock::now() < deadline) {
        if (win32_poll_event(h)) { ret_stdcall(cpu, 2, 0); return; }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ret_stdcall(cpu, 2, 0x102u);
}

void win32_CreateThread(Cpu& cpu) {
    uint32_t start_va = arg32(cpu, 2);
    uint32_t param    = arg32(cpu, 3);
    uint32_t flags    = arg32(cpu, 4);
    uint32_t tid_va   = arg32(cpu, 5);

    auto obj = std::make_shared<GuestThreadObj>();
    obj->suspended.store((flags & 4u) != 0, std::memory_order_release); // CREATE_SUSPENDED
    obj->tid = g_next_tid.fetch_add(1, std::memory_order_relaxed);
    if (tid_va) cpu.wr32(tid_va, obj->tid);

    uint32_t h = 0;
    {
        std::lock_guard<std::mutex> lock(g_thr_mtx);
        h = g_next_thr_handle++;
        g_threads[h] = obj;
    }

    C2_LOGI("CreateThread(start=0x%08X, param=0x%08X, suspended=%d) -> 0x%X (tid=%u)",
            start_va, param, obj->suspended.load() ? 1 : 0, h, obj->tid);

    obj->thr = std::thread([obj, start_va, param]() {
        g_cur_tid = obj->tid;
        g_cur_thread_obj = obj.get();
        g_cur_cs_depth = 0;
        {
            std::unique_lock<std::mutex> lk(obj->mtx);
            obj->parked.store(obj->suspended.load(std::memory_order_acquire), std::memory_order_release);
            obj->cv.wait(lk, [&]() {
                return !obj->suspended.load(std::memory_order_acquire) ||
                        obj->terminated.load(std::memory_order_acquire);
            });
            obj->parked.store(false, std::memory_order_release);
            if (obj->terminated.load(std::memory_order_acquire)) {
                obj->exited.store(true, std::memory_order_release);
                obj->cv.notify_all();
                g_cur_thread_obj = nullptr;
                return;
            }
            obj->started = true;
        }
        uint32_t teb_va = 0;
        uint32_t stack_top = Guest::alloc_thread_stack(teb_va);
        if (stack_top) {
            Cpu tcpu{};
            tcpu.mem     = Guest::arena;
            tcpu.esp     = stack_top - 0x40u;
            tcpu.ebp     = tcpu.esp;
            tcpu.fs_base = teb_va;
            obj->has_jmp = true;
            if (setjmp(obj->exit_jmp) == 0) {
                invoke_guest_stdcall(tcpu, start_va, {param});
            }
            obj->has_jmp = false;
            Guest::free_thread_stack(stack_top);
        }
        g_cur_thread_obj = nullptr;
        {
            std::lock_guard<std::mutex> lk(obj->mtx);
            obj->exited.store(true, std::memory_order_release);
        }
        obj->cv.notify_all();
        C2_LOGI("Guest thread tid=%u exited cleanly", obj->tid);
    });

    ret_stdcall(cpu, 6, h);
}

void win32_ResumeThread(Cpu& cpu) {
    uint32_t h = arg32(cpu, 0);
    std::shared_ptr<GuestThreadObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_thr_mtx);
        auto it = g_threads.find(h);
        if (it != g_threads.end()) obj = it->second;
    }
    if (obj) {
        std::lock_guard<std::mutex> lk(obj->mtx);
        obj->suspended.store(false, std::memory_order_release);
        obj->cv.notify_all();
    }
    ret_stdcall(cpu, 1, 1);
}
void win32_SuspendThread(Cpu& cpu) {
    uint32_t h = arg32(cpu, 0);
    std::shared_ptr<GuestThreadObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_thr_mtx);
        auto it = g_threads.find(h);
        if (it != g_threads.end()) obj = it->second;
    }
    if (obj && !obj->exited.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lk(obj->mtx);
        obj->suspended.store(true, std::memory_order_release);
        obj->cv.notify_all();
        if (std::this_thread::get_id() != obj->thr.get_id()) {
            obj->cv.wait_for(lk, std::chrono::milliseconds(100), [&]() {
                return obj->parked.load(std::memory_order_acquire) ||
                       obj->exited.load(std::memory_order_acquire);
            });
        }
    }
    ret_stdcall(cpu, 1, 0);
}
void win32_TerminateThread(Cpu& cpu) {
    uint32_t h = arg32(cpu, 0);
    std::shared_ptr<GuestThreadObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_thr_mtx);
        auto it = g_threads.find(h);
        if (it != g_threads.end()) obj = it->second;
    }
    if (obj) {
        C2_LOGI("TerminateThread(0x%X, tid=%u) -> stopping & joining worker cleanly", h, obj->tid);
        {
            std::lock_guard<std::mutex> lk(obj->mtx);
            obj->terminated.store(true, std::memory_order_release);
            obj->suspended.store(false, std::memory_order_release);
        }
        obj->cv.notify_all();
        if (obj->thr.joinable() && std::this_thread::get_id() != obj->thr.get_id()) {
            obj->thr.join();
        }
    }
    ret_stdcall(cpu, 2, 1);
}
void win32_SetThreadPriority(Cpu& cpu) { ret_stdcall(cpu, 2, 1); }
void win32_GetCurrentThread(Cpu& cpu)  { ret_stdcall(cpu, 0, 0xFFFFFFFEu); }
void win32_GetCurrentThreadId(Cpu& cpu){ ret_stdcall(cpu, 0, g_cur_tid); }
void win32_GetCurrentProcess(Cpu& cpu) { ret_stdcall(cpu, 0, 0xFFFFFFFFu); }

void win32_TlsAlloc(Cpu& cpu) {
    for (uint32_t i = 0; i < 32; ++i) {
        uint32_t bit = 1u << i;
        if ((g_tls_alloc_mask.fetch_or(bit) & bit) == 0) {
            g_tls_slots[i] = 0;
            ret_stdcall(cpu, 0, i);
            return;
        }
    }
    ret_stdcall(cpu, 0, 0xFFFFFFFFu);
}
void win32_TlsFree(Cpu& cpu) {
    uint32_t idx = arg32(cpu, 0);
    if (idx < 32) g_tls_alloc_mask.fetch_and(~(1u << idx));
    ret_stdcall(cpu, 1, 1);
}
void win32_TlsGetValue(Cpu& cpu) {
    uint32_t idx = arg32(cpu, 0);
    ret_stdcall(cpu, 1, (idx < 64) ? g_tls_slots[idx] : 0u);
}
void win32_TlsSetValue(Cpu& cpu) {
    uint32_t idx = arg32(cpu, 0), val = arg32(cpu, 1);
    if (idx < 64) g_tls_slots[idx] = val;
    ret_stdcall(cpu, 2, 1);
}

// Dynamic loading / Process / CRT / Locale
void win32_LoadLibraryA(Cpu& cpu) {
    std::string name = read_guest_str(cpu, arg32(cpu, 0));
    std::string up = name;
    std::transform(up.begin(), up.end(), up.begin(), [](unsigned char c){ return static_cast<char>(std::toupper(c)); });
    uint32_t h = (up.find("USER32") != std::string::npos) ? HMOD_USER32 : 0u;
    ret_stdcall(cpu, 1, h);
}
void win32_GetProcAddress(Cpu& cpu) {
    uint32_t hmod = arg32(cpu, 0);
    std::string proc = read_guest_str(cpu, arg32(cpu, 1));
    uint32_t res = 0;
    if (hmod == HMOD_USER32 && proc == "MessageBoxA") {
        res = register_thunk(&win32_MessageBoxA, "USER32!MessageBoxA");
    }
    ret_stdcall(cpu, 2, res);
}
void win32_GetModuleHandleA(Cpu& cpu) {
    uint32_t p = arg32(cpu, 0);
    if (!p) { ret_stdcall(cpu, 1, HMOD_MAIN); return; }
    ret_stdcall(cpu, 1, HMOD_MAIN);
}
void win32_GetCommandLineA(Cpu& cpu) { ret_stdcall(cpu, 0, ensure_cmdline_va()); }
void win32_GetStartupInfoA(Cpu& cpu) {
    uint32_t p = arg32(cpu, 0);
    if (p) { Guest::ensure_committed(p, 68); std::memset(cpu.mem + p, 0, 68); cpu.wr32(p, 68); }
    ret_stdcall(cpu, 1, 0);
}
void win32_GetEnvironmentStrings(Cpu& cpu)   { ret_stdcall(cpu, 0, ensure_env_a_va()); }
void win32_GetEnvironmentStringsW(Cpu& cpu)  { ret_stdcall(cpu, 0, ensure_env_w_va()); }
void win32_FreeEnvironmentStringsA(Cpu& cpu) { ret_stdcall(cpu, 1, 1); }
void win32_FreeEnvironmentStringsW(Cpu& cpu) { ret_stdcall(cpu, 1, 1); }
void win32_SetEnvironmentVariableA(Cpu& cpu) { ret_stdcall(cpu, 2, 1); }
void win32_GetStdHandle(Cpu& cpu) {
    uint32_t n = arg32(cpu, 0);
    if (n == 0xFFFFFFF5u) ret_stdcall(cpu, 1, 0x1001u);
    else if (n == 0xFFFFFFF4u) ret_stdcall(cpu, 1, 0x1002u);
    else ret_stdcall(cpu, 1, 0x1000u);
}
void win32_SetStdHandle(Cpu& cpu)   { ret_stdcall(cpu, 2, 1); }
void win32_GetFileType(Cpu& cpu)    { ret_stdcall(cpu, 1, 2); }
void win32_SetHandleCount(Cpu& cpu) { ret_stdcall(cpu, 1, arg32(cpu, 0)); }
void win32_GetACP(Cpu& cpu)         { ret_stdcall(cpu, 0, 1252u); }
void win32_GetOEMCP(Cpu& cpu)       { ret_stdcall(cpu, 0, 437u); }
void win32_GetCPInfo(Cpu& cpu) {
    uint32_t p = arg32(cpu, 1);
    if (p) { Guest::ensure_committed(p, 20); std::memset(cpu.mem + p, 0, 20); cpu.wr32(p, 1); cpu.wr8(p + 4, '?'); }
    ret_stdcall(cpu, 2, 1);
}
void win32_IsValidCodePage(Cpu& cpu)    { ret_stdcall(cpu, 1, 1); }
void win32_IsValidLocale(Cpu& cpu)      { ret_stdcall(cpu, 2, 1); }
void win32_GetUserDefaultLCID(Cpu& cpu) { ret_stdcall(cpu, 0, 0x0409u); }
void win32_EnumSystemLocalesA(Cpu& cpu) { ret_stdcall(cpu, 2, 1); }
void win32_GetLocaleInfoA(Cpu& cpu) {
    uint32_t buf = arg32(cpu, 2), sz = arg32(cpu, 3);
    const char* s = "1252";
    if (!buf || sz == 0) { ret_stdcall(cpu, 4, 5); return; }
    ret_stdcall(cpu, 4, write_guest_str(cpu, buf, s, sz) + 1);
}
void win32_GetLocaleInfoW(Cpu& cpu) {
    uint32_t buf = arg32(cpu, 2), sz = arg32(cpu, 3);
    if (!buf || sz == 0) { ret_stdcall(cpu, 4, 5); return; }
    const char* s = "1252";
    uint32_t n = std::min<uint32_t>(4, sz - 1);
    for (uint32_t i = 0; i < n; ++i) cpu.wr16(buf + i * 2, static_cast<uint8_t>(s[i]));
    cpu.wr16(buf + n * 2, 0);
    ret_stdcall(cpu, 4, n + 1);
}

void win32_MultiByteToWideChar(Cpu& cpu) {
    uint32_t src_va = arg32(cpu, 2); int32_t cb_mb = argi32(cpu, 3);
    uint32_t dst_va = arg32(cpu, 4); int32_t cch_wc = argi32(cpu, 5);
    if (!src_va) { ret_stdcall(cpu, 6, 0); return; }
    int32_t len = (cb_mb < 0) ? static_cast<int32_t>(std::strlen(reinterpret_cast<const char*>(cpu.mem + src_va)) + 1) : cb_mb;
    if (cch_wc == 0 || !dst_va) { ret_stdcall(cpu, 6, static_cast<uint32_t>(len)); return; }
    int32_t n = std::min(len, cch_wc);
    for (int32_t i = 0; i < n; ++i) cpu.wr16(dst_va + static_cast<uint32_t>(i * 2), cpu.rd8(src_va + static_cast<uint32_t>(i)));
    ret_stdcall(cpu, 6, static_cast<uint32_t>(n));
}
void win32_WideCharToMultiByte(Cpu& cpu) {
    uint32_t src_va = arg32(cpu, 2); int32_t cch_wc = argi32(cpu, 3);
    uint32_t dst_va = arg32(cpu, 4); int32_t cb_mb = argi32(cpu, 5);
    if (!src_va) { ret_stdcall(cpu, 8, 0); return; }
    int32_t len = 0;
    if (cch_wc < 0) { while (cpu.rd16(src_va + static_cast<uint32_t>(len * 2)) != 0) ++len; ++len; }
    else len = cch_wc;
    if (cb_mb == 0 || !dst_va) { ret_stdcall(cpu, 8, static_cast<uint32_t>(len)); return; }
    int32_t n = std::min(len, cb_mb);
    for (int32_t i = 0; i < n; ++i) {
        uint16_t ch = cpu.rd16(src_va + static_cast<uint32_t>(i * 2));
        cpu.wr8(dst_va + static_cast<uint32_t>(i), ch < 0x100 ? static_cast<uint8_t>(ch) : '?');
    }
    ret_stdcall(cpu, 8, static_cast<uint32_t>(n));
}

static uint16_t classify_ctype1(uint16_t ch) {
    uint16_t f = 0;
    if (ch < 128) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (std::isupper(c)) f |= 0x0001u;
        if (std::islower(c)) f |= 0x0002u;
        if (std::isdigit(c)) f |= 0x0004u;
        if (std::isspace(c)) f |= 0x0008u;
        if (std::ispunct(c)) f |= 0x0010u;
        if (std::iscntrl(c)) f |= 0x0020u;
        if (c == ' ' || c == '\t') f |= 0x0040u;
        if (std::isxdigit(c)) f |= 0x0080u;
        if (std::isalpha(c)) f |= 0x0100u;
    }
    return f;
}
void win32_GetStringTypeA(Cpu& cpu) {
    uint32_t src = arg32(cpu, 2); int32_t cnt = argi32(cpu, 3); uint32_t dst = arg32(cpu, 4);
    if (cnt < 0) cnt = static_cast<int32_t>(std::strlen(reinterpret_cast<const char*>(cpu.mem + src)) + 1);
    for (int32_t i = 0; i < cnt; ++i) cpu.wr16(dst + static_cast<uint32_t>(i * 2), classify_ctype1(cpu.rd8(src + static_cast<uint32_t>(i))));
    ret_stdcall(cpu, 5, 1);
}
void win32_GetStringTypeW(Cpu& cpu) {
    uint32_t src = arg32(cpu, 1); int32_t cnt = argi32(cpu, 2); uint32_t dst = arg32(cpu, 3);
    if (cnt < 0) { cnt = 0; while (cpu.rd16(src + static_cast<uint32_t>(cnt * 2))) ++cnt; ++cnt; }
    for (int32_t i = 0; i < cnt; ++i) cpu.wr16(dst + static_cast<uint32_t>(i * 2), classify_ctype1(cpu.rd16(src + static_cast<uint32_t>(i * 2))));
    ret_stdcall(cpu, 4, 1);
}
void win32_LCMapStringA(Cpu& cpu) {
    uint32_t flags = arg32(cpu, 1), src = arg32(cpu, 2); int32_t slen = argi32(cpu, 3);
    uint32_t dst = arg32(cpu, 4); int32_t dlen = argi32(cpu, 5);
    if (slen < 0) slen = static_cast<int32_t>(std::strlen(reinterpret_cast<const char*>(cpu.mem + src)) + 1);
    if (dlen == 0 || !dst) { ret_stdcall(cpu, 6, static_cast<uint32_t>(slen)); return; }
    int32_t n = std::min(slen, dlen);
    for (int32_t i = 0; i < n; ++i) {
        unsigned char c = cpu.rd8(src + static_cast<uint32_t>(i));
        if (flags & 0x100u) c = static_cast<unsigned char>(std::tolower(c));
        else if (flags & 0x200u) c = static_cast<unsigned char>(std::toupper(c));
        cpu.wr8(dst + static_cast<uint32_t>(i), c);
    }
    ret_stdcall(cpu, 6, static_cast<uint32_t>(n));
}
void win32_LCMapStringW(Cpu& cpu) {
    uint32_t flags = arg32(cpu, 1), src = arg32(cpu, 2); int32_t slen = argi32(cpu, 3);
    uint32_t dst = arg32(cpu, 4); int32_t dlen = argi32(cpu, 5);
    if (slen < 0) { slen = 0; while (cpu.rd16(src + static_cast<uint32_t>(slen * 2))) ++slen; ++slen; }
    if (dlen == 0 || !dst) { ret_stdcall(cpu, 6, static_cast<uint32_t>(slen)); return; }
    int32_t n = std::min(slen, dlen);
    for (int32_t i = 0; i < n; ++i) {
        uint16_t c = cpu.rd16(src + static_cast<uint32_t>(i * 2));
        if (c < 128) {
            if (flags & 0x100u) c = static_cast<uint16_t>(std::tolower(c));
            else if (flags & 0x200u) c = static_cast<uint16_t>(std::toupper(c));
        }
        cpu.wr16(dst + static_cast<uint32_t>(i * 2), c);
    }
    ret_stdcall(cpu, 6, static_cast<uint32_t>(n));
}
void win32_CompareStringA(Cpu& cpu) {
    uint32_t flags = arg32(cpu, 1), s1 = arg32(cpu, 2); int32_t c1 = argi32(cpu, 3);
    uint32_t s2 = arg32(cpu, 4); int32_t c2 = argi32(cpu, 5);
    std::string a = (c1 < 0) ? read_guest_str(cpu, s1) : std::string(reinterpret_cast<const char*>(cpu.mem + s1), static_cast<size_t>(c1));
    std::string b = (c2 < 0) ? read_guest_str(cpu, s2) : std::string(reinterpret_cast<const char*>(cpu.mem + s2), static_cast<size_t>(c2));
    if (flags & 1u) {
        std::transform(a.begin(), a.end(), a.begin(), [](unsigned char ch){ return static_cast<char>(std::tolower(ch)); });
        std::transform(b.begin(), b.end(), b.begin(), [](unsigned char ch){ return static_cast<char>(std::tolower(ch)); });
    }
    int cmp = a.compare(b);
    ret_stdcall(cpu, 6, cmp < 0 ? 1u : (cmp > 0 ? 3u : 2u));
}
void win32_CompareStringW(Cpu& cpu) { ret_stdcall(cpu, 6, 2u); }

void win32_GetLastError(Cpu& cpu) { ret_stdcall(cpu, 0, g_last_error); }
void win32_SetLastError(Cpu& cpu) { g_last_error = arg32(cpu, 0); ret_stdcall(cpu, 1, 0); }
void win32_FormatMessageA(Cpu& cpu) {
    uint32_t flags = arg32(cpu, 0), buf = arg32(cpu, 4);
    if ((flags & 0x100u) && buf) { // FORMAT_MESSAGE_ALLOCATE_BUFFER
        uint32_t s = Guest::heap_alloc(32, true);
        write_guest_str(cpu, s, "OK", 32);
        cpu.wr32(buf, s);
        ret_stdcall(cpu, 7, 2);
        return;
    }
    ret_stdcall(cpu, 7, 0);
}
void win32_OutputDebugStringA(Cpu& cpu) {
    std::string s = read_guest_str(cpu, arg32(cpu, 0));
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    if (!s.empty()) C2_LOGI("[DBG] %s", s.c_str());
    ret_stdcall(cpu, 1, 0);
}
void win32_ExitProcess(Cpu& cpu) {
    uint32_t code = arg32(cpu, 0);
    C2_LOGI("ExitProcess(%u) called!", code);
    cpu.halted = true;
    cpu.exit_code = static_cast<int>(code);
    std::exit(static_cast<int>(code));
}
void win32_FatalAppExitA(Cpu& cpu) {
    C2_LOGE("FatalAppExitA: %s", read_guest_str(cpu, arg32(cpu, 1)).c_str());
    std::exit(1);
}
void win32_TerminateProcess(Cpu& cpu) { ret_stdcall(cpu, 2, 1); }
void win32_CreateProcessA(Cpu& cpu)   { ret_stdcall(cpu, 10, 0); }
void win32_GetExitCodeProcess(Cpu& cpu) { uint32_t p = arg32(cpu, 1); if (p) cpu.wr32(p, 0); ret_stdcall(cpu, 2, 1); }
void win32_IsBadReadPtr(Cpu& cpu)  { ret_stdcall(cpu, 2, arg32(cpu, 0) < 0x10000u ? 1u : 0u); }
void win32_IsBadWritePtr(Cpu& cpu) { ret_stdcall(cpu, 2, arg32(cpu, 0) < 0x10000u ? 1u : 0u); }
void win32_IsBadCodePtr(Cpu& cpu)  { ret_stdcall(cpu, 1, arg32(cpu, 0) < 0x10000u ? 1u : 0u); }
void win32_UnhandledExceptionFilter(Cpu& cpu)    { ret_stdcall(cpu, 1, 0); }
void win32_SetUnhandledExceptionFilter(Cpu& cpu) { ret_stdcall(cpu, 1, 0); }
void win32_SetConsoleCtrlHandler(Cpu& cpu)       { ret_stdcall(cpu, 2, 1); }
void win32_RaiseException(Cpu& cpu) {
    C2_LOGE("RaiseException(code=0x%08X) at IP 0x%08X", arg32(cpu, 0), cpu.last_ip);
    ret_stdcall(cpu, 4, 0);
}
void win32_RtlUnwind(Cpu& cpu) { ret_stdcall(cpu, 4, 0); }

// -----------------------------------------------------------------------------
// USER32 Shims
// -----------------------------------------------------------------------------
void win32_RegisterClassA(Cpu& cpu) {
    uint32_t wc = arg32(cpu, 0);
    if (wc) {
        uint32_t wndproc = cpu.rd32(wc + 4);
        std::string cls = read_guest_str(cpu, cpu.rd32(wc + 36));
        g_wndclasses[cls] = wndproc;
        if (cls == "Commandos 2" || !g_main_wndproc) {
            g_main_wndproc = wndproc;
            win32_set_window_hwnd(g_main_hwnd, wndproc);
        }
        C2_LOGI("RegisterClassA('%s', wndproc=0x%08X)", cls.c_str(), wndproc);
    }
    ret_stdcall(cpu, 1, 0xC001u);
}
void win32_UnregisterClassA(Cpu& cpu) { ret_stdcall(cpu, 2, 1); }
void win32_CreateWindowExA(Cpu& cpu) {
    std::string cls   = read_guest_str(cpu, arg32(cpu, 1));
    std::string title = read_guest_str(cpu, arg32(cpu, 2));
    g_win_style = arg32(cpu, 3);
    C2_LOGI("CreateWindowExA('%s', '%s') -> 0x%08X", cls.c_str(), title.c_str(), g_main_hwnd);
    ret_stdcall(cpu, 12, g_main_hwnd);
}
void win32_DestroyWindow(Cpu& cpu)      { ret_stdcall(cpu, 1, 1); }
void win32_ShowWindow(Cpu& cpu)         { ret_stdcall(cpu, 2, 1); }
void win32_UpdateWindow(Cpu& cpu)       { ret_stdcall(cpu, 1, 1); }
void win32_MoveWindow(Cpu& cpu)         { ret_stdcall(cpu, 6, 1); }
void win32_SetWindowPos(Cpu& cpu)       { ret_stdcall(cpu, 7, 1); }
void win32_GetWindowLongA(Cpu& cpu)     { ret_stdcall(cpu, 2, argi32(cpu, 1) == -16 ? g_win_style : 0u); }
void win32_SetWindowLongA(Cpu& cpu) {
    int32_t idx = argi32(cpu, 1); uint32_t val = arg32(cpu, 2);
    uint32_t prev = (idx == -16) ? g_win_style : 0u;
    if (idx == -16) g_win_style = val;
    ret_stdcall(cpu, 3, prev);
}
void win32_GetWindowRect(Cpu& cpu) {
    uint32_t rc = arg32(cpu, 1);
    int w = 640, h = 480; gfx_get_logical_size(w, h);
    if (rc) { cpu.wr32(rc + 0, 0); cpu.wr32(rc + 4, 0); cpu.wr32(rc + 8, static_cast<uint32_t>(w)); cpu.wr32(rc + 12, static_cast<uint32_t>(h)); }
    ret_stdcall(cpu, 2, 1);
}
void win32_GetClientRect(Cpu& cpu)      { win32_GetWindowRect(cpu); }
void win32_AdjustWindowRect(Cpu& cpu)   { ret_stdcall(cpu, 3, 1); }
void win32_AdjustWindowRectEx(Cpu& cpu) { ret_stdcall(cpu, 4, 1); }
void win32_GetDesktopWindow(Cpu& cpu)   { ret_stdcall(cpu, 0, 0x00030000u); }
void win32_GetMenu(Cpu& cpu)            { ret_stdcall(cpu, 1, 0); }
void win32_FindWindowA(Cpu& cpu)        { ret_stdcall(cpu, 2, 0); }
void win32_SetFocus(Cpu& cpu)           { ret_stdcall(cpu, 1, g_main_hwnd); }
void win32_GetFocus(Cpu& cpu)           { ret_stdcall(cpu, 0, g_main_hwnd); }
void win32_SetActiveWindow(Cpu& cpu)    { ret_stdcall(cpu, 1, g_main_hwnd); }
void win32_SetForegroundWindow(Cpu& cpu){ ret_stdcall(cpu, 1, 1); }
void win32_SetCapture(Cpu& cpu)         { uint32_t prev = g_capture_hwnd; g_capture_hwnd = arg32(cpu, 0); ret_stdcall(cpu, 1, prev); }
void win32_GetCapture(Cpu& cpu)         { ret_stdcall(cpu, 0, g_capture_hwnd); }
void win32_ReleaseCapture(Cpu& cpu)     { g_capture_hwnd = 0; ret_stdcall(cpu, 0, 1); }
void win32_SetCursorPos(Cpu& cpu)       { input_set_mouse_pos(argi32(cpu, 0), argi32(cpu, 1)); ret_stdcall(cpu, 2, 1); }
void win32_GetCursorPos(Cpu& cpu) {
    uint32_t pt = arg32(cpu, 0);
    int x = 0, y = 0; input_get_mouse_pos(x, y);
    if (pt) { cpu.wr32(pt + 0, static_cast<uint32_t>(x)); cpu.wr32(pt + 4, static_cast<uint32_t>(y)); }
    ret_stdcall(cpu, 1, 1);
}
void win32_SetCursor(Cpu& cpu)          { ret_stdcall(cpu, 1, 0); }
void win32_LoadCursorA(Cpu& cpu)        { ret_stdcall(cpu, 2, 0x00070002u); }
void win32_ShowCursor(Cpu& cpu)         { ret_stdcall(cpu, 1, 0); }
void win32_LoadIconA(Cpu& cpu)          { ret_stdcall(cpu, 2, 0x00070001u); }
void win32_GetDoubleClickTime(Cpu& cpu) { ret_stdcall(cpu, 0, 500u); }
void win32_GetKeyState(Cpu& cpu) {
    uint32_t vk = arg32(cpu, 0) & 0xFFu;
    ret_stdcall(cpu, 1, win32_is_vk_down(static_cast<uint8_t>(vk)) ? 0xFFFF8000u : 0u);
}
void win32_GetAsyncKeyState(Cpu& cpu) {
    uint32_t vk = arg32(cpu, 0) & 0xFFu;
    ret_stdcall(cpu, 1, win32_is_vk_down(static_cast<uint8_t>(vk)) ? 0xFFFF8000u : 0u);
}
void win32_InvalidateRect(Cpu& cpu)     { ret_stdcall(cpu, 3, 1); }
void win32_BeginPaint(Cpu& cpu)         { ret_stdcall(cpu, 2, 0x00050001u); }
void win32_EndPaint(Cpu& cpu)           { ret_stdcall(cpu, 2, 1); }
void win32_FillRect(Cpu& cpu)           { ret_stdcall(cpu, 3, 1); }
void win32_SetRect(Cpu& cpu) {
    uint32_t rc = arg32(cpu, 0);
    if (rc) { cpu.wr32(rc + 0, arg32(cpu, 1)); cpu.wr32(rc + 4, arg32(cpu, 2)); cpu.wr32(rc + 8, arg32(cpu, 3)); cpu.wr32(rc + 12, arg32(cpu, 4)); }
    ret_stdcall(cpu, 5, 1);
}
void win32_GetDC(Cpu& cpu)              { ret_stdcall(cpu, 1, 0x00050001u); }
void win32_ReleaseDC(Cpu& cpu)          { ret_stdcall(cpu, 2, 1); }
void win32_MapWindowPoints(Cpu& cpu)    { ret_stdcall(cpu, 4, 0); }
void win32_ClientToScreen(Cpu& cpu)     { ret_stdcall(cpu, 2, 1); }
void win32_ScreenToClient(Cpu& cpu)     { ret_stdcall(cpu, 2, 1); }
void win32_WindowFromPoint(Cpu& cpu)    { ret_stdcall(cpu, 2, g_main_hwnd); }
void win32_SystemParametersInfoA(Cpu& cpu) {
    uint32_t action = arg32(cpu, 0), pv = arg32(cpu, 2);
    if (action == 0x30u && pv) { // SPI_GETWORKAREA
        cpu.wr32(pv + 0, 0); cpu.wr32(pv + 4, 0);
        cpu.wr32(pv + 8, 1920); cpu.wr32(pv + 12, 1080);
    }
    ret_stdcall(cpu, 4, 1);
}

void win32_PeekMessageA(Cpu& cpu) {
    gfx_pump_events(cpu, false);
    uint32_t msg_va = arg32(cpu, 0);
    uint32_t remove = arg32(cpu, 4);
    GuestMsg m{};
    {
        std::lock_guard<std::mutex> lock(g_msg_mtx);
        if (g_msg_queue.empty()) { ret_stdcall(cpu, 5, 0); return; }
        m = g_msg_queue.front();
        if (remove & 1u) g_msg_queue.pop_front();
    }
    if (msg_va) { Guest::ensure_committed(msg_va, sizeof(m)); std::memcpy(cpu.mem + msg_va, &m, sizeof(m)); }
    ret_stdcall(cpu, 5, 1);
}
void win32_TranslateMessage(Cpu& cpu) { ret_stdcall(cpu, 1, 1); }
void win32_DispatchMessageA(Cpu& cpu) {
    uint32_t msg_va = arg32(cpu, 0);
    uint32_t res = 0;
    if (msg_va && g_main_wndproc) {
        GuestMsg m{};
        std::memcpy(&m, cpu.mem + msg_va, sizeof(m));
        res = invoke_guest_stdcall(cpu, g_main_wndproc, {m.hwnd, m.message, m.wParam, m.lParam});
    }
    ret_stdcall(cpu, 1, res);
}
void win32_SendMessageA(Cpu& cpu) {
    uint32_t hwnd = arg32(cpu, 0), msg = arg32(cpu, 1), wp = arg32(cpu, 2), lp = arg32(cpu, 3);
    uint32_t res = 0;
    if (hwnd == g_main_hwnd && g_main_wndproc) {
        res = invoke_guest_stdcall(cpu, g_main_wndproc, {hwnd, msg, wp, lp});
    }
    ret_stdcall(cpu, 4, res);
}
void win32_DefWindowProcA(Cpu& cpu) {
    if (arg32(cpu, 1) == 0x0010u) win32_post_guest_msg(0x0012u, 0, 0);
    ret_stdcall(cpu, 4, 0);
}
void win32_PostQuitMessage(Cpu& cpu) {
    win32_post_guest_msg(0x0012u, arg32(cpu, 0), 0);
    ret_stdcall(cpu, 1, 0);
}
void win32_MsgWaitForMultipleObjects(Cpu& cpu) {
    uint32_t nCount   = arg32(cpu, 0);
    uint32_t pHandles = arg32(cpu, 1);
    uint32_t timeout  = arg32(cpu, 3);
    if (pHandles && nCount > 0 && nCount <= 64) {
        for (uint32_t i = 0; i < nCount; ++i) {
            uint32_t h = cpu.rd32(pHandles + i * 4u);
            if (win32_poll_event(h)) {
                ret_stdcall(cpu, 5, i); // WAIT_OBJECT_0 + i
                return;
            }
        }
    }
    if (timeout > 0 && timeout != 0xFFFFFFFFu) {
        std::this_thread::sleep_for(std::chrono::milliseconds(std::min(timeout, 16u)));
    }
    ret_stdcall(cpu, 5, 0x00000102u); // WAIT_TIMEOUT
}

void win32_MessageBoxA(Cpu& cpu) {
    std::string text = read_guest_str(cpu, arg32(cpu, 1));
    std::string cap  = read_guest_str(cpu, arg32(cpu, 2));
    C2_LOGW("MessageBoxA('%s'): '%s'", cap.c_str(), text.c_str());
    ret_stdcall(cpu, 4, 1);
}

// __cdecl vararg guest wsprintfA!
void win32_wsprintfA(Cpu& cpu) {
    uint32_t dst_va = cpu.rd32(cpu.esp + 4u);
    uint32_t fmt_va = cpu.rd32(cpu.esp + 8u);
    uint32_t arg_sp = cpu.esp + 12u;
    std::string fmt = read_guest_str(cpu, fmt_va);
    std::string out;
    out.reserve(fmt.size() + 64);

    for (size_t i = 0; i < fmt.size(); ) {
        if (fmt[i] != '%') { out.push_back(fmt[i++]); continue; }
        ++i;
        if (i < fmt.size() && fmt[i] == '%') { out.push_back('%'); ++i; continue; }
        std::string spec = "%";
        while (i < fmt.size() && (fmt[i] == '-' || fmt[i] == '+' || fmt[i] == ' ' || fmt[i] == '0' || fmt[i] == '#')) spec.push_back(fmt[i++]);
        while (i < fmt.size() && std::isdigit(static_cast<unsigned char>(fmt[i]))) spec.push_back(fmt[i++]);
        if (i < fmt.size() && fmt[i] == '.') {
            spec.push_back(fmt[i++]);
            while (i < fmt.size() && std::isdigit(static_cast<unsigned char>(fmt[i]))) spec.push_back(fmt[i++]);
        }
        while (i < fmt.size() && (fmt[i] == 'l' || fmt[i] == 'h')) ++i;
        if (i >= fmt.size()) break;
        char conv = fmt[i++];
        uint32_t val = cpu.rd32(arg_sp);
        arg_sp += 4u;
        char tmp[256];
        if (conv == 's' || conv == 'S') {
            std::string s = read_guest_str(cpu, val);
            spec.push_back('s');
            std::snprintf(tmp, sizeof(tmp), spec.c_str(), s.c_str());
            out += tmp;
        } else if (conv == 'd' || conv == 'i') {
            spec.push_back('d');
            std::snprintf(tmp, sizeof(tmp), spec.c_str(), static_cast<int32_t>(val));
            out += tmp;
        } else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
            spec.push_back(conv);
            std::snprintf(tmp, sizeof(tmp), spec.c_str(), val);
            out += tmp;
        } else if (conv == 'c' || conv == 'C') {
            out.push_back(static_cast<char>(val & 0xFFu));
        } else if (conv == 'p') {
            std::snprintf(tmp, sizeof(tmp), "%08X", val);
            out += tmp;
        }
    }
    uint32_t n = write_guest_str(cpu, dst_va, out.c_str(), 1024);
    ret_cdecl(cpu, n);
}

// Clipboard & Win32 Dialog stubs (editor-only dialogs)
void win32_OpenClipboard(Cpu& cpu)      { ret_stdcall(cpu, 1, 1); }
void win32_CloseClipboard(Cpu& cpu)     { ret_stdcall(cpu, 0, 1); }
void win32_EmptyClipboard(Cpu& cpu)     { std::lock_guard<std::mutex> l(g_clip_mtx); g_clip_guest_va = 0; ret_stdcall(cpu, 0, 1); }
void win32_GetClipboardData(Cpu& cpu)   { std::lock_guard<std::mutex> l(g_clip_mtx); ret_stdcall(cpu, 1, g_clip_guest_va); }
void win32_SetClipboardData(Cpu& cpu)   { std::lock_guard<std::mutex> l(g_clip_mtx); g_clip_guest_va = arg32(cpu, 1); ret_stdcall(cpu, 2, g_clip_guest_va); }
void win32_CreateDialogParamA(Cpu& cpu) { ret_stdcall(cpu, 5, 0); }
void win32_EndDialog(Cpu& cpu)          { ret_stdcall(cpu, 2, 1); }
void win32_IsDialogMessageA(Cpu& cpu)   { ret_stdcall(cpu, 2, 0); }
void win32_GetDlgItem(Cpu& cpu)         { ret_stdcall(cpu, 2, 0); }
void win32_SendDlgItemMessageA(Cpu& cpu){ ret_stdcall(cpu, 5, 0); }
void win32_CheckDlgButton(Cpu& cpu)     { ret_stdcall(cpu, 3, 1); }
void win32_CheckRadioButton(Cpu& cpu)   { ret_stdcall(cpu, 4, 1); }
void win32_IsDlgButtonChecked(Cpu& cpu) { ret_stdcall(cpu, 2, 0); }
void win32_GetDlgItemTextA(Cpu& cpu)    { ret_stdcall(cpu, 4, 0); }
void win32_SetDlgItemTextA(Cpu& cpu)    { ret_stdcall(cpu, 3, 1); }

// -----------------------------------------------------------------------------
// GDI32 Shims
// -----------------------------------------------------------------------------
void win32_GetDeviceCaps(Cpu& cpu) {
    int32_t idx = argi32(cpu, 1);
    if (idx == 8) ret_stdcall(cpu, 2, 1920u);      // HORZRES
    else if (idx == 10) ret_stdcall(cpu, 2, 1080u);// VERTRES
    else if (idx == 12) ret_stdcall(cpu, 2, 16u);  // BITSPIXEL -> match 16-bit RGB565!
    else if (idx == 14) ret_stdcall(cpu, 2, 1u);   // PLANES
    else if (idx == 88 || idx == 90) ret_stdcall(cpu, 2, 96u);
    else ret_stdcall(cpu, 2, 1u);
}
void win32_BitBlt(Cpu& cpu) {
    gfx_gdi_bitblt(arg32(cpu, 0), argi32(cpu, 1), argi32(cpu, 2),
                   argi32(cpu, 3), argi32(cpu, 4),
                   arg32(cpu, 5), argi32(cpu, 6), argi32(cpu, 7));
    ret_stdcall(cpu, 9, 1);
}
void win32_StretchBlt(Cpu& cpu) {
    gfx_gdi_stretchblt(arg32(cpu, 0), argi32(cpu, 1), argi32(cpu, 2), argi32(cpu, 3), argi32(cpu, 4),
                       arg32(cpu, 5), argi32(cpu, 6), argi32(cpu, 7), argi32(cpu, 8), argi32(cpu, 9));
    ret_stdcall(cpu, 11, 1);
}
void win32_SetStretchBltMode(Cpu& cpu)   { ret_stdcall(cpu, 2, 3u); }
void win32_GetStockObject(Cpu& cpu)      { ret_stdcall(cpu, 1, 0x0005F000u + arg32(cpu, 0)); }
void win32_CreateFontIndirectA(Cpu& cpu) { ret_stdcall(cpu, 1, g_next_gdi_handle++); }
void win32_CreateSolidBrush(Cpu& cpu)    { ret_stdcall(cpu, 1, g_next_gdi_handle++); }
void win32_GetObjectA(Cpu& cpu)          { ret_stdcall(cpu, 3, 0); }
void win32_SelectObject(Cpu& cpu)        { ret_stdcall(cpu, 2, 0x0005F000u); }
void win32_DeleteObject(Cpu& cpu)        { ret_stdcall(cpu, 1, 1); }

// -----------------------------------------------------------------------------
// ADVAPI32 / OLE32 / IMM32 / COMDLG32 / COMCTL32 / WINMM / DPLAYX
// -----------------------------------------------------------------------------
void win32_RegOpenKeyExA(Cpu& cpu)       { ret_stdcall(cpu, 5, 2); } // ERROR_FILE_NOT_FOUND -> fallback to CWD!
void win32_RegQueryInfoKeyA(Cpu& cpu)    { ret_stdcall(cpu, 12, 2); }
void win32_RegEnumValueA(Cpu& cpu)       { ret_stdcall(cpu, 8, 259); } // ERROR_NO_MORE_ITEMS
void win32_RegCloseKey(Cpu& cpu)         { ret_stdcall(cpu, 1, 0); }

void win32_CoInitialize(Cpu& cpu)        { ret_stdcall(cpu, 1, 0); }
void win32_CoUninitialize(Cpu& cpu)      { ret_stdcall(cpu, 0, 0); }
void win32_CoCreateInstance(Cpu& cpu) {
    // DirectPlay 4 & AMMultiMediaStream -> fail cleanly with E_NOINTERFACE
    uint32_t ppv = arg32(cpu, 4);
    if (ppv) cpu.wr32(ppv, 0);
    ret_stdcall(cpu, 5, 0x80004002u);
}

void win32_ImmGetContext(Cpu& cpu)       { ret_stdcall(cpu, 1, 0); }
void win32_ImmSetOpenStatus(Cpu& cpu)    { ret_stdcall(cpu, 2, 0); }
void win32_ChooseFontA(Cpu& cpu)         { ret_stdcall(cpu, 1, 0); }
void win32_GetSaveFileNameA(Cpu& cpu)    { ret_stdcall(cpu, 1, 0); }
void win32_InitCommonControls(Cpu& cpu)  { ret_stdcall(cpu, 0, 0); }

void win32_timeGetTime(Cpu& cpu) {
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - g_start_time).count();
    ret_stdcall(cpu, 0, static_cast<uint32_t>(ms));
}

void win32_DirectPlayLobbyCreateA(Cpu& cpu) {
    uint32_t pp = arg32(cpu, 1);
    if (pp) cpu.wr32(pp, 0);
    ret_stdcall(cpu, 5, 0x88770100u); // DPERR_UNAVAILABLE
}

} // namespace comm2
