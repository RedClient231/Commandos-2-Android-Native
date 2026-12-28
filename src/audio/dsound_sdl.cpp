#include "win32/win32_common.hpp"
#include "lifted/comm2_decls.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#ifndef COMM2_HEADLESS_BUILD
#include <SDL.h>
#endif

namespace comm2 {

namespace {

enum AudioComKind : uint32_t {
    COM_DSOUND   = 10,
    COM_DSBUFFER = 11,
    COM_DSNOTIFY = 12,
};

struct NotifyPos {
    uint32_t offset; // byte offset, or 0xFFFFFFFF (DSBPN_OFFSETSTOP)
    uint32_t event_handle;
};

struct SharedPcmMem {
    uint32_t va = 0;
    uint32_t bytes = 0;
    ~SharedPcmMem() {
        if (va) Guest::heap_free(va);
    }
};

struct SoundBufObj {
    uint32_t guest_va = 0;
    std::shared_ptr<SharedPcmMem> pcm_mem;
    uint32_t buf_va = 0;
    uint32_t buf_bytes = 0;
    bool     is_primary = false;

    uint16_t channels = 2;
    uint16_t bits = 16;
    uint32_t orig_freq = 22050;
    uint32_t cur_freq = 22050;
    int32_t  volume_mb = 0;
    int32_t  pan_mb = 0;

    bool     playing = false;
    bool     looping = false;
    double   play_pos = 0.0; // in frames

    std::vector<NotifyPos> notifies;
};

struct AudioState {
    std::mutex mtx;
    std::vector<SoundBufObj*> buffers;
    uint32_t out_rate = 22050;
    uint64_t played_count = 0;
    uint64_t completed_count = 0;
    uint32_t vt_ds = 0;
    uint32_t vt_buf = 0;
    uint32_t vt_notify = 0;
#ifndef COMM2_HEADLESS_BUILD
    SDL_AudioDeviceID dev_id = 0;
    FILE* rec_fp = nullptr;
    bool  rec_checked = false;
#endif
};

AudioState g_aud;

static inline float mb_to_gain(int32_t mb) {
    if (mb <= -9999) return 0.0f;
    if (mb >= 0) return 1.0f;
    return std::pow(10.0f, static_cast<float>(mb) / 2000.0f);
}

// Soft-knee limiter above +/-0.85 so overlapping SFX + music stay loud and punchy without harsh clipping
static inline float soft_clip(float x) {
    if (x > 0.85f)  return 0.85f + 0.15f * std::tanh((x - 0.85f) / 0.15f);
    if (x < -0.85f) return -0.85f + 0.15f * std::tanh((x + 0.85f) / 0.15f);
    return x;
}

void fire_notifies_range(SoundBufObj* b, uint32_t prev_byte, uint32_t cur_byte,
                         bool wrapped, bool reached_end, bool explicit_stop) {
    for (const auto& np : b->notifies) {
        if (!np.event_handle) continue;
        if (np.offset == 0xFFFFFFFFu) {
            if (reached_end || explicit_stop) win32_signal_event(np.event_handle);
        } else if (!explicit_stop) {
            // Disjoint half-open partition [prev_byte, cur_byte) mod buf_bytes.
            // CRITICAL: Commandos 2 one-shot SFX (fn_004506f0) register a SINGLE position notify at
            // `buf_bytes - nBlockAlign` (the exact last frame) instead of DSBPN_OFFSETSTOP!
            // When playback naturally finishes (reached_end=true), cur_byte == b->buf_bytes, so
            // checking [prev_byte, cur_byte) fires that end-of-buffer notify reliably and frees
            // the SFX channel! On explicit Stop() (explicit_stop=true), position notifies do NOT fire.
            bool crossed = false;
            if (!wrapped) {
                crossed = (np.offset >= prev_byte && np.offset < cur_byte);
            } else {
                crossed = (np.offset >= prev_byte || np.offset < cur_byte);
            }
            if (crossed) win32_signal_event(np.event_handle);
        }
    }
}

#ifndef COMM2_HEADLESS_BUILD
void sdl_audio_callback(void* /*userdata*/, Uint8* stream, int len) {
    std::memset(stream, 0, static_cast<size_t>(len));
    const int out_frames = len / 4; // stereo S16LSB
    if (out_frames <= 0) return;

    static thread_local std::vector<float> mix_buf;
    mix_buf.assign(static_cast<size_t>(out_frames) * 2u, 0.0f);

    std::lock_guard<std::mutex> lock(g_aud.mtx);
    for (SoundBufObj* b : g_aud.buffers) {
        if (!b || b->is_primary || !b->playing || !b->buf_va || b->buf_bytes == 0) continue;
        const uint32_t frame_bytes = static_cast<uint32_t>(b->channels) * (b->bits / 8u);
        if (frame_bytes == 0) continue;
        const uint32_t total_frames = b->buf_bytes / frame_bytes;
        if (total_frames == 0) continue;

        float gain = mb_to_gain(b->volume_mb);
        float pan_l = (b->pan_mb > 0) ? mb_to_gain(-b->pan_mb) : 1.0f;
        float pan_r = (b->pan_mb < 0) ? mb_to_gain(b->pan_mb)  : 1.0f;
        float gl = gain * pan_l * 0.72f;
        float gr = gain * pan_r * 0.72f;

        const double step = static_cast<double>(b->cur_freq) / static_cast<double>(g_aud.out_rate);
        const uint8_t* pcm = Guest::arena + b->buf_va;

        uint32_t prev_byte = (static_cast<uint32_t>(b->play_pos) * frame_bytes) % b->buf_bytes;
        bool wrapped = false;
        bool reached_end = false;

        for (int i = 0; i < out_frames; ++i) {
            uint32_t fi = static_cast<uint32_t>(b->play_pos);
            if (fi >= total_frames) {
                if (b->looping) {
                    b->play_pos = std::fmod(b->play_pos, static_cast<double>(total_frames));
                    fi = static_cast<uint32_t>(b->play_pos);
                    wrapped = true;
                } else {
                    b->playing = false;
                    b->play_pos = 0.0;
                    reached_end = true;
                    break;
                }
            }
            const float frac = static_cast<float>(b->play_pos - static_cast<double>(fi));
            const uint32_t fi1 = (fi + 1u < total_frames) ? (fi + 1u) : (b->looping ? 0u : fi);
            float sl = 0.0f, sr = 0.0f;
            if (b->bits == 16) {
                const int16_t* s16 = reinterpret_cast<const int16_t*>(pcm);
                if (b->channels == 1) {
                    float a = static_cast<float>(s16[fi]);
                    float c = static_cast<float>(s16[fi1]);
                    sl = sr = (a + frac * (c - a)) * (1.0f / 32768.0f);
                } else {
                    float l0 = static_cast<float>(s16[fi * 2]);
                    float l1 = static_cast<float>(s16[fi1 * 2]);
                    float r0 = static_cast<float>(s16[fi * 2 + 1]);
                    float r1 = static_cast<float>(s16[fi1 * 2 + 1]);
                    sl = (l0 + frac * (l1 - l0)) * (1.0f / 32768.0f);
                    sr = (r0 + frac * (r1 - r0)) * (1.0f / 32768.0f);
                }
            } else if (b->bits == 8) {
                if (b->channels == 1) {
                    float a = static_cast<float>(pcm[fi]) - 128.0f;
                    float c = static_cast<float>(pcm[fi1]) - 128.0f;
                    sl = sr = (a + frac * (c - a)) * (1.0f / 128.0f);
                } else {
                    float l0 = static_cast<float>(pcm[fi * 2]) - 128.0f;
                    float l1 = static_cast<float>(pcm[fi1 * 2]) - 128.0f;
                    float r0 = static_cast<float>(pcm[fi * 2 + 1]) - 128.0f;
                    float r1 = static_cast<float>(pcm[fi1 * 2 + 1]) - 128.0f;
                    sl = (l0 + frac * (l1 - l0)) * (1.0f / 128.0f);
                    sr = (r0 + frac * (r1 - r0)) * (1.0f / 128.0f);
                }
            }
            mix_buf[static_cast<size_t>(i) * 2 + 0] += sl * gl;
            mix_buf[static_cast<size_t>(i) * 2 + 1] += sr * gr;
            b->play_pos += step;
        }

        // Catch wrap/stop that happened right on the final output frame of this callback!
        if (!reached_end && static_cast<uint32_t>(b->play_pos) >= total_frames) {
            if (b->looping) {
                b->play_pos = std::fmod(b->play_pos, static_cast<double>(total_frames));
                wrapped = true;
            } else {
                b->playing = false;
                b->play_pos = 0.0;
                reached_end = true;
            }
        }
        if (reached_end) {
            g_aud.completed_count++;
        }

        uint32_t cur_byte = reached_end ? b->buf_bytes : ((static_cast<uint32_t>(b->play_pos) * frame_bytes) % b->buf_bytes);
        fire_notifies_range(b, prev_byte, cur_byte, wrapped, reached_end, false);
    }

    int16_t* out = reinterpret_cast<int16_t*>(stream);
    for (int i = 0; i < out_frames * 2; ++i) {
        float v = std::clamp(soft_clip(mix_buf[static_cast<size_t>(i)]), -1.0f, 1.0f);
        out[i] = static_cast<int16_t>(v * 32767.0f);
    }

    if (g_aud.rec_fp) {
        std::fwrite(stream, 1, static_cast<size_t>(len), g_aud.rec_fp);
        std::fflush(g_aud.rec_fp);
    }
}
#endif

void ensure_audio_device() {
#ifndef COMM2_HEADLESS_BUILD
    if (g_headless || g_aud.dev_id != 0) return;
    if (!g_aud.rec_checked && !g_save_dir.empty()) {
        g_aud.rec_checked = true;
        std::string flag_path = g_save_dir + "/.rec_audio";
        if (FILE* f = std::fopen(flag_path.c_str(), "rb")) {
            std::fclose(f);
            std::string pcm_path = g_save_dir + "/rec_audio.pcm";
            g_aud.rec_fp = std::fopen(pcm_path.c_str(), "wb");
            if (g_aud.rec_fp) {
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                C2_LOGI("Audio capture tap active at epoch_ms=%lld -> %s", (long long)ms, pcm_path.c_str());
            }
        }
    }
    SDL_AudioSpec want{}, have{};
    want.freq = 22050;
    want.format = AUDIO_S16LSB;
    want.channels = 2;
    want.samples = 512;
    want.callback = sdl_audio_callback;
    g_aud.dev_id = SDL_OpenAudioDevice(nullptr, 0, &want, &have, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
    if (g_aud.dev_id != 0) {
        g_aud.out_rate = static_cast<uint32_t>(have.freq);
        SDL_PauseAudioDevice(g_aud.dev_id, 0);
        C2_LOGI("SDL2 Audio opened: %d Hz, %d ch, %d samples", have.freq, have.channels, have.samples);
    } else {
        C2_LOGW("SDL_OpenAudioDevice failed: %s", SDL_GetError());
    }
#endif
}

void aud_AddRef(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    ret_stdcall(cpu, 1, sl ? ++sl->ref_count : 1);
}
void aud_Release(Cpu& cpu) {
    uint32_t obj = arg32(cpu, 0);
    ComSlot* sl = com_get_slot(cpu, obj);
    uint32_t rc = 0;
    if (sl && sl->ref_count > 0) {
        rc = --sl->ref_count;
        if (rc == 0) {
            if (sl->kind == COM_DSBUFFER && sl->impl) {
                auto* b = static_cast<SoundBufObj*>(sl->impl);
                std::lock_guard<std::mutex> lock(g_aud.mtx);
                g_aud.buffers.erase(std::remove(g_aud.buffers.begin(), g_aud.buffers.end(), b), g_aud.buffers.end());
                delete b;
            }
            com_destroy_slot(cpu, obj);
        }
    }
    ret_stdcall(cpu, 1, rc);
}
void aud_ok_1(Cpu& cpu) { ret_stdcall(cpu, 1, 0); }
void aud_ok_2(Cpu& cpu) { ret_stdcall(cpu, 2, 0); }
void aud_ok_3(Cpu& cpu) { ret_stdcall(cpu, 3, 0); }
void aud_ok_4(Cpu& cpu) { ret_stdcall(cpu, 4, 0); }
void aud_ok_5(Cpu& cpu) { ret_stdcall(cpu, 5, 0); }

// IDirectSound
void ds_CreateSoundBuffer(Cpu& cpu) {
    uint32_t desc = arg32(cpu, 1), pp_buf = arg32(cpu, 2);
    uint32_t flags = cpu.rd32(desc + 4);
    uint32_t bytes = cpu.rd32(desc + 8);
    uint32_t wfx_va = cpu.rd32(desc + 16);

    auto* b = new SoundBufObj();
    b->is_primary = (flags & 1u) != 0;
    if (wfx_va) {
        b->channels  = std::max<uint16_t>(1, cpu.rd16(wfx_va + 2));
        uint32_t fq  = cpu.rd32(wfx_va + 4);
        b->orig_freq = fq ? std::clamp(fq, 1000u, 100000u) : 22050u;
        b->cur_freq  = b->orig_freq;
        b->bits      = std::max<uint16_t>(8, cpu.rd16(wfx_va + 14));
    }
    if (!b->is_primary && bytes > 0) {
        b->buf_bytes = bytes;
        b->buf_va = Guest::heap_alloc(bytes + 16, true);
        b->pcm_mem = std::make_shared<SharedPcmMem>();
        b->pcm_mem->va = b->buf_va;
        b->pcm_mem->bytes = bytes;
    }
    b->guest_va = com_create_object(g_aud.vt_buf, b, COM_DSBUFFER);
    {
        std::lock_guard<std::mutex> lock(g_aud.mtx);
        g_aud.buffers.push_back(b);
    }
    if (pp_buf) cpu.wr32(pp_buf, b->guest_va);
    ret_stdcall(cpu, 4, 0);
}

void ds_GetCaps(Cpu& cpu) {
    uint32_t caps = arg32(cpu, 1);
    if (caps) {
        Guest::ensure_committed(caps, 0x60);
        std::memset(cpu.mem + caps + 4, 0, 0x5C);
        cpu.wr32(caps + 4, 0x00000FDFu);
        cpu.wr32(caps + 8, 8000);
        cpu.wr32(caps + 12, 48000);
        cpu.wr32(caps + 24, 32);
    }
    ret_stdcall(cpu, 2, 0);
}

void ds_DuplicateSoundBuffer(Cpu& cpu) {
    ComSlot* ssl = com_get_slot(cpu, arg32(cpu, 1));
    uint32_t pp_dst = arg32(cpu, 2);
    if (!ssl || !ssl->impl) { ret_stdcall(cpu, 3, 0x80070057u); return; }
    auto* src = static_cast<SoundBufObj*>(ssl->impl);
    auto* dup = new SoundBufObj(*src);
    dup->playing = false;
    dup->play_pos = 0.0;
    dup->notifies.clear();
    dup->guest_va = com_create_object(g_aud.vt_buf, dup, COM_DSBUFFER);
    {
        std::lock_guard<std::mutex> lock(g_aud.mtx);
        g_aud.buffers.push_back(dup);
    }
    if (pp_dst) cpu.wr32(pp_dst, dup->guest_va);
    ret_stdcall(cpu, 3, 0);
}

void ds_GetSpeakerConfig(Cpu& cpu) {
    uint32_t p = arg32(cpu, 1);
    if (p) cpu.wr32(p, 6);
    ret_stdcall(cpu, 2, 0);
}

// IDirectSoundNotify
void dsn_SetNotificationPositions(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t count = arg32(cpu, 1);
    uint32_t arr   = arg32(cpu, 2);
    if (sl && sl->impl) {
        std::lock_guard<std::mutex> lock(g_aud.mtx);
        auto* b = static_cast<SoundBufObj*>(sl->impl);
        b->notifies.clear();
        if (arr && count > 0 && count <= 64) {
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t off = cpu.rd32(arr + i * 8u + 0u);
                uint32_t ev  = cpu.rd32(arr + i * 8u + 4u);
                b->notifies.push_back(NotifyPos{off, ev});
            }
        }
    }
    ret_stdcall(cpu, 3, 0);
}

// IDirectSoundBuffer
void dsb_QueryInterface(Cpu& cpu) {
    uint32_t self = arg32(cpu, 0), riid = arg32(cpu, 1), ppv = arg32(cpu, 2);
    ComSlot* sl = com_get_slot(cpu, self);
    uint32_t g0 = riid ? cpu.rd32(riid) : 0;
    // IID_IDirectSoundNotify = B0210783-89CD-11D0-AF08-00A0C925CD16
    if (g0 == 0xB0210783u && sl && sl->impl) {
        uint32_t obj = com_create_object(g_aud.vt_notify, sl->impl, COM_DSNOTIFY);
        if (ppv) cpu.wr32(ppv, obj);
        ret_stdcall(cpu, 3, 0);
        return;
    }
    // IID_IUnknown / IID_IDirectSoundBuffer
    if (sl && (g0 == 0x00000000u || g0 == 0x279AFA85u)) {
        sl->ref_count++;
        if (ppv) cpu.wr32(ppv, self);
        ret_stdcall(cpu, 3, 0);
        return;
    }
    if (ppv) cpu.wr32(ppv, 0);
    ret_stdcall(cpu, 3, 0x80004002u); // E_NOINTERFACE
}

void dsb_GetCaps(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t caps = arg32(cpu, 1);
    if (sl && sl->impl && caps) {
        auto* b = static_cast<SoundBufObj*>(sl->impl);
        cpu.wr32(caps + 4, b->is_primary ? 1u : 0x101E2u);
        cpu.wr32(caps + 8, b->buf_bytes);
    }
    ret_stdcall(cpu, 2, 0);
}

void dsb_GetCurrentPosition(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t p_play = arg32(cpu, 1), p_write = arg32(cpu, 2);
    uint32_t byte_pos = 0;
    if (sl && sl->impl) {
        std::lock_guard<std::mutex> lock(g_aud.mtx);
        auto* b = static_cast<SoundBufObj*>(sl->impl);
        uint32_t fb = static_cast<uint32_t>(b->channels) * (b->bits / 8u);
        byte_pos = static_cast<uint32_t>(b->play_pos) * fb;
        if (b->buf_bytes > 0) byte_pos %= b->buf_bytes;
    }
    if (p_play)  cpu.wr32(p_play, byte_pos);
    if (p_write) cpu.wr32(p_write, byte_pos);
    ret_stdcall(cpu, 3, 0);
}

void dsb_GetFormat(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t wfx = arg32(cpu, 1), sz = arg32(cpu, 2), written = arg32(cpu, 3);
    if (sl && sl->impl && wfx && sz >= 16) {
        auto* b = static_cast<SoundBufObj*>(sl->impl);
        uint16_t align = static_cast<uint16_t>(b->channels * (b->bits / 8));
        cpu.wr16(wfx + 0, 1);
        cpu.wr16(wfx + 2, b->channels);
        cpu.wr32(wfx + 4, b->orig_freq);
        cpu.wr32(wfx + 8, b->orig_freq * align);
        cpu.wr16(wfx + 12, align);
        cpu.wr16(wfx + 14, b->bits);
        if (sz >= 18) cpu.wr16(wfx + 16, 0);
    }
    if (written) cpu.wr32(written, 18);
    ret_stdcall(cpu, 4, 0);
}

void dsb_GetVolume(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t out = arg32(cpu, 1);
    if (out) cpu.wr32(out, (sl && sl->impl) ? static_cast<uint32_t>(static_cast<SoundBufObj*>(sl->impl)->volume_mb) : 0u);
    ret_stdcall(cpu, 2, 0);
}
void dsb_GetPan(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t out = arg32(cpu, 1);
    if (out) cpu.wr32(out, (sl && sl->impl) ? static_cast<uint32_t>(static_cast<SoundBufObj*>(sl->impl)->pan_mb) : 0u);
    ret_stdcall(cpu, 2, 0);
}
void dsb_GetFrequency(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t out = arg32(cpu, 1);
    if (out) cpu.wr32(out, (sl && sl->impl) ? static_cast<SoundBufObj*>(sl->impl)->cur_freq : 22050u);
    ret_stdcall(cpu, 2, 0);
}
void dsb_GetStatus(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t out = arg32(cpu, 1);
    uint32_t st = 0;
    if (sl && sl->impl) {
        std::lock_guard<std::mutex> lock(g_aud.mtx);
        auto* b = static_cast<SoundBufObj*>(sl->impl);
        if (b->playing) {
            st |= 1u;
            if (b->looping) st |= 4u;
        }
    }
    if (out) cpu.wr32(out, st);
    ret_stdcall(cpu, 2, 0);
}

void dsb_Lock(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t off = arg32(cpu, 1), bytes = arg32(cpu, 2);
    uint32_t pp1 = arg32(cpu, 3), pb1 = arg32(cpu, 4), pp2 = arg32(cpu, 5), pb2 = arg32(cpu, 6);
    uint32_t flags = arg32(cpu, 7);
    if (!sl || !sl->impl) { ret_stdcall(cpu, 8, 0x80070057u); return; }
    auto* b = static_cast<SoundBufObj*>(sl->impl);
    if (flags & 2u) {
        off = 0; bytes = b->buf_bytes; // DSBLOCK_ENTIREBUFFER
    } else if (flags & 1u) {
        // DSBLOCK_FROMWRITECURSOR
        std::lock_guard<std::mutex> lock(g_aud.mtx);
        uint32_t fb = std::max(1u, static_cast<uint32_t>(b->channels) * (b->bits / 8u));
        off = static_cast<uint32_t>(b->play_pos) * fb;
    }
    if (b->buf_bytes == 0 || !b->buf_va) {
        if (pp1) cpu.wr32(pp1, 0); if (pb1) cpu.wr32(pb1, 0);
        if (pp2) cpu.wr32(pp2, 0); if (pb2) cpu.wr32(pb2, 0);
        ret_stdcall(cpu, 8, 0);
        return;
    }
    off %= b->buf_bytes;
    if (bytes > b->buf_bytes) bytes = b->buf_bytes;
    uint32_t n1 = std::min(bytes, b->buf_bytes - off);
    uint32_t n2 = bytes - n1;
    if (pp1) cpu.wr32(pp1, b->buf_va + off);
    if (pb1) cpu.wr32(pb1, n1);
    if (pp2) cpu.wr32(pp2, n2 ? b->buf_va : 0u);
    if (pb2) cpu.wr32(pb2, n2);
    ret_stdcall(cpu, 8, 0);
}

void dsb_Play(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t flags = arg32(cpu, 3);
    if (sl && sl->impl) {
        std::lock_guard<std::mutex> lock(g_aud.mtx);
        auto* b = static_cast<SoundBufObj*>(sl->impl);
        b->playing = true;
        b->looping = (flags & 1u) != 0;
        if (!b->is_primary) {
            g_aud.played_count++;
            if (g_aud.played_count <= 8 || (g_aud.played_count % 25) == 0) {
                C2_LOGI("DSound Play #%llu (bytes=%u, freq=%u, ch=%u, loop=%d, notifies=%zu, vol=%d, active=%zu, done=%llu)",
                        (unsigned long long)g_aud.played_count, b->buf_bytes, b->cur_freq,
                        b->channels, b->looping ? 1 : 0, b->notifies.size(),
                        b->volume_mb, g_aud.buffers.size(), (unsigned long long)g_aud.completed_count);
            }
        }
    }
    ret_stdcall(cpu, 4, 0);
}

void dsb_SetCurrentPosition(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t pos = arg32(cpu, 1);
    if (sl && sl->impl) {
        std::lock_guard<std::mutex> lock(g_aud.mtx);
        auto* b = static_cast<SoundBufObj*>(sl->impl);
        uint32_t fb = std::max(1u, static_cast<uint32_t>(b->channels) * (b->bits / 8u));
        if (b->buf_bytes > 0) pos %= b->buf_bytes;
        b->play_pos = static_cast<double>(pos / fb);
    }
    ret_stdcall(cpu, 2, 0);
}

void dsb_SetFormat(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t wfx = arg32(cpu, 1);
    if (sl && sl->impl && wfx) {
        std::lock_guard<std::mutex> lock(g_aud.mtx);
        auto* b = static_cast<SoundBufObj*>(sl->impl);
        b->channels  = std::max<uint16_t>(1, cpu.rd16(wfx + 2));
        b->orig_freq = std::max<uint32_t>(8000, cpu.rd32(wfx + 4));
        b->cur_freq  = b->orig_freq;
        b->bits      = std::max<uint16_t>(8, cpu.rd16(wfx + 14));
    }
    ret_stdcall(cpu, 2, 0);
}

void dsb_SetVolume(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    if (sl && sl->impl) {
        std::lock_guard<std::mutex> lock(g_aud.mtx);
        static_cast<SoundBufObj*>(sl->impl)->volume_mb = argi32(cpu, 1);
    }
    ret_stdcall(cpu, 2, 0);
}
void dsb_SetPan(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    if (sl && sl->impl) {
        std::lock_guard<std::mutex> lock(g_aud.mtx);
        static_cast<SoundBufObj*>(sl->impl)->pan_mb = argi32(cpu, 1);
    }
    ret_stdcall(cpu, 2, 0);
}
void dsb_SetFrequency(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    uint32_t f = arg32(cpu, 1);
    if (sl && sl->impl) {
        std::lock_guard<std::mutex> lock(g_aud.mtx);
        auto* b = static_cast<SoundBufObj*>(sl->impl);
        b->cur_freq = (f == 0) ? b->orig_freq : std::clamp(f, 1000u, 100000u);
    }
    ret_stdcall(cpu, 2, 0);
}
void dsb_Stop(Cpu& cpu) {
    ComSlot* sl = com_get_slot(cpu, arg32(cpu, 0));
    if (sl && sl->impl) {
        std::lock_guard<std::mutex> lock(g_aud.mtx);
        auto* b = static_cast<SoundBufObj*>(sl->impl);
        bool was_playing = b->playing;
        b->playing = false;
        if (was_playing) fire_notifies_range(b, 0, 0, false, false, true);
    }
    ret_stdcall(cpu, 1, 0);
}

} // namespace

void audio_init_subsystem() {
    LiftedFn ds[11] = {
        &aud_ok_3, &aud_AddRef, &aud_Release,
        &ds_CreateSoundBuffer, &ds_GetCaps, &ds_DuplicateSoundBuffer,
        &aud_ok_3, &aud_ok_1, &ds_GetSpeakerConfig, &aud_ok_2, &aud_ok_2
    };
    g_aud.vt_ds = com_create_vtable(ds, 11, "IDirectSound");

    LiftedFn dsb[21] = {
        &dsb_QueryInterface, &aud_AddRef, &aud_Release,
        &dsb_GetCaps, &dsb_GetCurrentPosition, &dsb_GetFormat,
        &dsb_GetVolume, &dsb_GetPan, &dsb_GetFrequency, &dsb_GetStatus,
        &aud_ok_3, &dsb_Lock, &dsb_Play, &dsb_SetCurrentPosition,
        &dsb_SetFormat, &dsb_SetVolume, &dsb_SetPan, &dsb_SetFrequency,
        &dsb_Stop, &aud_ok_5, &aud_ok_1
    };
    g_aud.vt_buf = com_create_vtable(dsb, 21, "IDirectSoundBuffer");

    LiftedFn dsn[4] = {
        &aud_ok_3, &aud_AddRef, &aud_Release, &dsn_SetNotificationPositions
    };
    g_aud.vt_notify = com_create_vtable(dsn, 4, "IDirectSoundNotify");
}

void audio_shutdown_subsystem() {
#ifndef COMM2_HEADLESS_BUILD
    if (g_aud.dev_id) {
        SDL_CloseAudioDevice(g_aud.dev_id);
        g_aud.dev_id = 0;
    }
    if (g_aud.rec_fp) {
        std::fclose(g_aud.rec_fp);
        g_aud.rec_fp = nullptr;
    }
#endif
}

void audio_set_paused(bool paused) {
#ifndef COMM2_HEADLESS_BUILD
    if (g_aud.dev_id) {
        SDL_PauseAudioDevice(g_aud.dev_id, paused ? 1 : 0);
    }
#else
    (void)paused;
#endif
}

void win32_DirectSoundCreate(Cpu& cpu) {
    uint32_t pp_ds = arg32(cpu, 1);
    ensure_audio_device();
    uint32_t obj = com_create_object(g_aud.vt_ds, &g_aud, COM_DSOUND);
    if (pp_ds) cpu.wr32(pp_ds, obj);
    C2_LOGI("DirectSoundCreate() -> 0x%08X", obj);
    ret_stdcall(cpu, 3, 0);
}

} // namespace comm2
