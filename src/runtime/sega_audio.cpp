#include "runtime/sega_audio.h"
#include "runtime/guest_mem.h"
#include "recomp/mem.h"

#include <windows.h>
#include <mmsystem.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

constexpr uint32_t kMixSampleRate = 48000u;
constexpr uint32_t kMixChunkFrames = 1024u;
constexpr int      kNumWaveBufs = 4;

struct SegaVoice {
    uint32_t handle = 0;
    uint32_t user_data = 0;
    uint32_t buf_va = 0;
    uint32_t buf_size = 0x10000u;
    uint32_t sample_rate = 48000u;
    uint32_t format = 0x20u;     /* 0x20 = 16-bit PCM, 0x08 = 8-bit PCM */
    uint32_t channels = 2u;
    uint32_t status = 0u;        /* 0 = stopped, 1 = playing, 2 = paused */
    uint32_t start_loop = 0u;
    uint32_t end_loop = 0u;
    uint32_t end_offset = 0u;
    int      looping = 0;
    double   play_frame_pos = 0.0;
    float    gain_l = 1.0f;
    float    gain_r = 1.0f;
    float    synth_gain = 1.0f;
    double   pitch_mult = 1.0;
    uint32_t send_route[2][7] = {
        { 0u, 1u, 0xFFFF0001u, 0xFFFF0001u, 0xFFFF0001u, 0xFFFF0001u, 0xFFFF0001u },
        { 0u, 1u, 0xFFFF0001u, 0xFFFF0001u, 0xFFFF0001u, 0xFFFF0001u, 0xFFFF0001u }
    };
    float    send_level[2][7] = {};
    bool     has_send_config = false;
    bool     releasing = false;
    float    release_gain = 1.0f;
    bool     owns_buf = false;
};

std::mutex g_audio_mutex;
uint32_t g_next_voice = 0x100u;
std::unordered_map<uint32_t, SegaVoice> g_voices;

int      g_mute = 0;
float    g_master_vol = 0.85f;
int      g_audio_diag = 0;
uint32_t g_diag_blocks = 0;

void apply_synth_param(SegaVoice& v, uint32_t param, int32_t val) {
    if (param == 0u) {
        /* HAVP_ATTENUATION: centibels (0.1 dB); 0 = full, >=960 (e.g. 0x5a0=1440) = silent */
        if (val <= 0) {
            v.synth_gain = 1.0f;
        } else if (val >= 960) {
            v.synth_gain = 0.0f;
        } else {
            v.synth_gain = powf(10.0f, -(float)val / 200.0f);
        }
    } else if (param == 1u) {
        /* HAVP_PITCH: signed cents */
        double c = std::clamp((double)val, -4800.0, 4800.0);
        v.pitch_mult = pow(2.0, c / 1200.0);
    }
}

void accumulate_send_route(uint32_t route, float lvl, float* out_l, float* out_r) {
    switch (route) {
    case 0u: *out_l += lvl; break;
    case 1u: *out_r += lvl; break;
    case 2u: *out_l += lvl * 0.45f; break;
    case 3u: *out_r += lvl * 0.45f; break;
    case 4u: *out_l += lvl * 0.35f; *out_r += lvl * 0.35f; break;
    case 5u: *out_l += lvl * 0.25f; *out_r += lvl * 0.25f; break;
    default: break;
    }
}

std::atomic<bool> g_mixer_running{false};
std::thread       g_mixer_thread;
HWAVEOUT          g_wave_out = nullptr;
HANDLE            g_wave_event = nullptr;
WAVEHDR           g_wave_hdrs[kNumWaveBufs] = {};
int16_t           g_wave_pcm[kNumWaveBufs][kMixChunkFrames * 2] = {};

uint32_t voice_bytes_per_frame(const SegaVoice& v) {
    uint32_t bps = (v.format == 0x08u) ? 1u : 2u;
    uint32_t ch = (v.channels >= 2u) ? 2u : 1u;
    return bps * ch;
}

void sample_voice_frame(const SegaVoice& v, uint32_t frame_idx, float* out_l, float* out_r) {
    if (!v.buf_va || !g_runtime.arena || v.buf_size == 0) {
        *out_l = 0.0f;
        *out_r = 0.0f;
        return;
    }
    uint32_t bpf = voice_bytes_per_frame(v);
    uint32_t total_frames = v.buf_size / bpf;
    if (total_frames == 0) {
        *out_l = 0.0f;
        *out_r = 0.0f;
        return;
    }
    uint32_t fi = frame_idx % total_frames;
    uint32_t off = fi * bpf;
    if ((uint64_t)v.buf_va + (uint64_t)off + (uint64_t)bpf > 0x100000000ULL) {
        *out_l = 0.0f;
        *out_r = 0.0f;
        return;
    }
    const uint8_t* ptr = g_runtime.arena + (uint64_t)v.buf_va + (uint64_t)off;

    if (v.format == 0x08u) {
        float l = ((int)ptr[0] - 128) / 128.0f;
        float r = (v.channels >= 2u) ? (((int)ptr[1] - 128) / 128.0f) : l;
        *out_l = l;
        *out_r = r;
    } else {
        int16_t s0 = 0, s1 = 0;
        memcpy(&s0, ptr, 2);
        if (v.channels >= 2u) {
            memcpy(&s1, ptr + 2, 2);
        } else {
            s1 = s0;
        }
        *out_l = (float)s0 / 32768.0f;
        *out_r = (float)s1 / 32768.0f;
    }
}

void mix_block(int16_t* dst, uint32_t frames) {
    float stack_accum[kMixChunkFrames * 2] = {};
    std::vector<float> fallback_accum;
    float* accum = stack_accum;
    if (frames > kMixChunkFrames) {
        fallback_accum.assign((size_t)frames * 2u, 0.0f);
        accum = fallback_accum.data();
    }
    int total_voices = 0, playing_voices = 0, stereo_bgm = 0, mono_sfx = 0, active_audible = 0;
    double bgm_sq_sum = 0.0, sfx_l_sq_sum = 0.0, sfx_r_sq_sum = 0.0;
    uint32_t diag_blk = g_diag_blocks++;
    bool do_diag_line = g_audio_diag && ((diag_blk % 94u) == 0u);

    {
        std::lock_guard<std::mutex> lock(g_audio_mutex);
        total_voices = (int)g_voices.size();
        for (auto& kv : g_voices) {
            SegaVoice& v = kv.second;
            if (v.status != 1u || v.buf_size == 0) continue;
            playing_voices++;
            if (v.channels >= 2u) stereo_bgm++;
            else mono_sfx++;

            uint32_t bpf = voice_bytes_per_frame(v);
            uint32_t total_frames = v.buf_size / bpf;
            if (total_frames == 0) continue;

            uint32_t end_f = (v.end_offset > 0 && v.end_offset <= v.buf_size)
                                 ? (v.end_offset / bpf)
                                 : total_frames;
            if (end_f == 0) end_f = total_frames;

            uint32_t loop_s = (v.start_loop < v.buf_size) ? (v.start_loop / bpf) : 0u;
            uint32_t loop_e = (v.end_loop > v.start_loop && v.end_loop <= v.buf_size)
                                  ? (v.end_loop / bpf)
                                  : total_frames;

            double step = ((double)(v.sample_rate ? v.sample_rate : kMixSampleRate) * v.pitch_mult) /
                          (double)kMixSampleRate;
            step = std::clamp(step, 0.05, 8.0);

            float l_c0 = 0.0f, r_c0 = 0.0f, l_c1 = 0.0f, r_c1 = 0.0f;
            if (v.has_send_config) {
                for (int s = 0; s < 7; ++s) {
                    if (v.send_level[0][s] > 0.0f) {
                        accumulate_send_route(v.send_route[0][s], v.send_level[0][s], &l_c0, &r_c0);
                    }
                    if (v.channels >= 2u && v.send_level[1][s] > 0.0f) {
                        accumulate_send_route(v.send_route[1][s], v.send_level[1][s], &l_c1, &r_c1);
                    }
                }
            } else {
                l_c0 = 1.0f;
                r_c1 = (v.channels >= 2u) ? 1.0f : 0.0f;
                if (v.channels < 2u) r_c0 = 1.0f;
            }
            l_c0 = std::min(l_c0, 1.25f);
            r_c0 = std::min(r_c0, 1.25f);
            l_c1 = std::min(l_c1, 1.25f);
            r_c1 = std::min(r_c1, 1.25f);

            float max_bus = std::max({ l_c0, r_c0, l_c1, r_c1 });
            bool audible = (max_bus * v.synth_gain * std::max(v.gain_l, v.gain_r) * v.release_gain) > 0.001f;
            if (audible) active_audible++;

            for (uint32_t i = 0; i < frames; ++i) {
                uint32_t f0 = (uint32_t)v.play_frame_pos;
                if (!v.looping && f0 >= end_f) {
                    v.status = 0u;
                    v.releasing = false;
                    break;
                }
                if (v.looping && loop_e > loop_s && v.play_frame_pos >= (double)loop_e) {
                    v.play_frame_pos = (double)loop_s + fmod(v.play_frame_pos - (double)loop_s, (double)(loop_e - loop_s));
                    f0 = (uint32_t)v.play_frame_pos;
                } else if (f0 >= total_frames) {
                    v.play_frame_pos = fmod(v.play_frame_pos, (double)total_frames);
                    f0 = (uint32_t)v.play_frame_pos;
                }

                if (v.releasing) {
                    v.release_gain -= (1.0f / 1200.0f);
                    if (v.release_gain <= 0.0f) {
                        v.release_gain = 0.0f;
                        v.status = 0u;
                        v.releasing = false;
                        break;
                    }
                }

                if (!g_mute && audible) {
                    float l0, r0, l1, r1;
                    sample_voice_frame(v, f0, &l0, &r0);
                    sample_voice_frame(v, f0 + 1u, &l1, &r1);
                    float frac = (float)(v.play_frame_pos - (double)f0);
                    float sl = (l0 + (l1 - l0) * frac) * v.gain_l;
                    float sr = (r0 + (r1 - r0) * frac) * v.gain_r;
                    float common = v.synth_gain * v.release_gain * g_master_vol;
                    if (v.channels >= 2u) {
                        float cl = (sl * l_c0 + sr * l_c1) * common;
                        float cr = (sl * r_c0 + sr * r_c1) * common;
                        accum[(size_t)i * 2u + 0u] += cl;
                        accum[(size_t)i * 2u + 1u] += cr;
                        bgm_sq_sum += (double)cl * (double)cl + (double)cr * (double)cr;
                    } else {
                        float cl = sl * l_c0 * common;
                        float cr = sl * r_c0 * common;
                        accum[(size_t)i * 2u + 0u] += cl;
                        accum[(size_t)i * 2u + 1u] += cr;
                        sfx_l_sq_sum += (double)cl * (double)cl;
                        sfx_r_sq_sum += (double)cr * (double)cr;
                    }
                }

                v.play_frame_pos += step;
            }
        }
    }

    uint32_t clipped = 0;
    for (uint32_t i = 0; i < frames * 2u; ++i) {
        if (fabsf(accum[i]) > 1.0f) clipped++;
        if (g_mute) {
            dst[i] = 0;
        } else {
            float s = tanhf(accum[i] * 0.70f);
            dst[i] = (int16_t)std::clamp(s * 32767.0f, -32767.0f, 32767.0f);
        }
    }

    if (do_diag_line) {
        double bgm_rms = sqrt(bgm_sq_sum / (double)(frames * 2u));
        double sfx_l_rms = sqrt(sfx_l_sq_sum / (double)frames);
        double sfx_r_rms = sqrt(sfx_r_sq_sum / (double)frames);
        double clip_pct = 100.0 * (double)clipped / (double)(frames * 2u);
        fprintf(stderr, "[AUDIO-DIAG] voices=%d playing=%d stereo_bgm=%d mono_sfx=%d active_audible=%d bgm_rms=%.4f sfx_L=%.4f sfx_R=%.4f clip_pct=%.1f%%\n",
                total_voices, playing_voices, stereo_bgm, mono_sfx, active_audible, bgm_rms, sfx_l_rms, sfx_r_rms, clip_pct);
    }
}

void close_wave_device() {
    if (g_wave_out) {
        waveOutReset(g_wave_out);
        for (int i = 0; i < kNumWaveBufs; ++i) {
            if (g_wave_hdrs[i].dwFlags & WHDR_PREPARED) {
                waveOutUnprepareHeader(g_wave_out, &g_wave_hdrs[i], sizeof(WAVEHDR));
            }
            memset(&g_wave_hdrs[i], 0, sizeof(WAVEHDR));
        }
        waveOutClose(g_wave_out);
        g_wave_out = nullptr;
    }
}

bool try_open_wave_device() {
    if (g_mute || g_wave_out) return g_wave_out != nullptr;
    if (waveOutGetNumDevs() == 0) return false;

    WAVEFORMATEX wfx = {};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = kMixSampleRate;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = 4;
    wfx.nAvgBytesPerSec = kMixSampleRate * 4;

    if (waveOutOpen(&g_wave_out, WAVE_MAPPER, &wfx, (DWORD_PTR)g_wave_event, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
        g_wave_out = nullptr;
        return false;
    }
    for (int i = 0; i < kNumWaveBufs; ++i) {
        memset(&g_wave_hdrs[i], 0, sizeof(WAVEHDR));
        g_wave_hdrs[i].lpData = reinterpret_cast<LPSTR>(g_wave_pcm[i]);
        g_wave_hdrs[i].dwBufferLength = kMixChunkFrames * 4u;
        if (waveOutPrepareHeader(g_wave_out, &g_wave_hdrs[i], sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            close_wave_device();
            return false;
        }
        mix_block(g_wave_pcm[i], kMixChunkFrames);
        if (waveOutWrite(g_wave_out, &g_wave_hdrs[i], sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            close_wave_device();
            return false;
        }
    }
    return true;
}

void mixer_thread_proc() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    g_wave_event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    uint32_t reopen_ticks = 0;

    if (!g_mute) {
        try_open_wave_device();
    }

    while (g_mixer_running.load()) {
        if (g_wave_out && !g_mute) {
            WaitForSingleObject(g_wave_event, 25);
            if (!g_mixer_running.load()) break;
            bool device_lost = false;
            for (int i = 0; i < kNumWaveBufs; ++i) {
                if (g_wave_hdrs[i].dwFlags & WHDR_DONE) {
                    mix_block(g_wave_pcm[i], kMixChunkFrames);
                    MMRESULT mr = waveOutWrite(g_wave_out, &g_wave_hdrs[i], sizeof(WAVEHDR));
                    if (mr != MMSYSERR_NOERROR) {
                        device_lost = true;
                        break;
                    }
                }
            }
            if (device_lost) {
                close_wave_device();
                reopen_ticks = 0;
            }
        } else {
            if (g_wave_out && g_mute) {
                close_wave_device();
            }
            /* Fallback / muted clock advancement + hot-plug audio output recovery every ~2s */
            WaitForSingleObject(g_wave_event, 21);
            if (!g_mixer_running.load()) break;
            mix_block(g_wave_pcm[0], kMixChunkFrames);
            if (!g_mute && (++reopen_ticks >= 96u)) {
                reopen_ticks = 0;
                try_open_wave_device();
            }
        }
    }

    close_wave_device();
    if (g_wave_event) {
        CloseHandle(g_wave_event);
        g_wave_event = nullptr;
    }
}

void ensure_mixer_started() {
    bool expected = false;
    if (g_mixer_running.compare_exchange_strong(expected, true)) {
        g_mixer_thread = std::thread(mixer_thread_proc);
    }
}

} // namespace

void sega_audio_configure(int mute, float master_volume) {
    g_mute = mute;
    g_master_vol = std::max(0.0f, std::min(1.0f, master_volume));
}

void sega_audio_set_diag(int enabled) {
    g_audio_diag = enabled ? 1 : 0;
}

void sega_audio_shutdown(void) {
    if (g_mixer_running.exchange(false)) {
        if (g_wave_event) SetEvent(g_wave_event);
        if (g_mixer_thread.joinable()) g_mixer_thread.join();
    }
}

int recomp_try_sega_audio_plt(RecompContext* ctx, const char* sym) {
    if (strncmp(sym, "SEGAAPI_", 8) != 0) {
        return 0;
    }

    const char* op = sym + 8;
    if (strcmp(op, "Init") == 0) {
        ensure_mixer_started();
        ctx->eax = 0;
        ctx->esp += 4u;
        return 1;
    }
    if (strcmp(op, "Exit") == 0) {
        sega_audio_shutdown();
        ctx->eax = 0;
        ctx->esp += 4u;
        return 1;
    }
    if (strcmp(op, "Reset") == 0) {
        std::lock_guard<std::mutex> lock(g_audio_mutex);
        for (auto& kv : g_voices) {
            kv.second.status = 0u;
            kv.second.play_frame_pos = 0.0;
        }
        ctx->eax = 0;
        ctx->esp += 4u;
        return 1;
    }

    if (strcmp(op, "CreateBuffer") == 0) {
        ensure_mixer_started();
        uint32_t cfg_va = MEM_R32(ctx, ctx->esp + 4u);
        uint32_t out_handle_va = MEM_R32(ctx, ctx->esp + 16u);
        if (out_handle_va == 0) {
            /* Support 3-arg variant just in case */
            out_handle_va = MEM_R32(ctx, ctx->esp + 12u);
        }

        SegaVoice v;
        if (cfg_va) {
            uint32_t sr = MEM_R32(ctx, cfg_va + 0x04u);
            uint32_t fmt = MEM_R32(ctx, cfg_va + 0x08u);
            uint32_t ch = MEM_R32(ctx, cfg_va + 0x0Cu);
            uint32_t sz = MEM_R32(ctx, cfg_va + 0x18u);
            uint32_t existing_buf = MEM_R32(ctx, cfg_va + 0x20u);

            v.sample_rate = (sr >= 4000u && sr <= 192000u) ? sr : 48000u;
            v.format = fmt ? fmt : 0x20u;
            v.channels = (ch == 1u || ch == 2u) ? ch : 2u;
            v.buf_size = (sz > 0u && sz <= 128u * 1024u * 1024u) ? sz : 0x10000u;
            v.owns_buf = (existing_buf == 0u);
            v.buf_va = existing_buf ? existing_buf : guest_calloc(1u, v.buf_size);
            MEM_W32(ctx, cfg_va + 0x20u, v.buf_va);
        } else {
            v.buf_size = 0x10000u;
            v.owns_buf = true;
            v.buf_va = guest_calloc(1u, v.buf_size);
        }

        std::lock_guard<std::mutex> lock(g_audio_mutex);
        uint32_t h = g_next_voice++;
        v.handle = h;
        g_voices[h] = v;
        if (out_handle_va) {
            MEM_W32(ctx, out_handle_va, h);
        }
        ctx->eax = 0;
        ctx->esp += 4u;
        return 1;
    }

    if (strcmp(op, "DestroyBuffer") == 0) {
        uint32_t h = MEM_R32(ctx, ctx->esp + 4u);
        uint32_t free_va = 0u;
        {
            std::lock_guard<std::mutex> lock(g_audio_mutex);
            auto it = g_voices.find(h);
            if (it != g_voices.end()) {
                if (it->second.owns_buf) free_va = it->second.buf_va;
                g_voices.erase(it);
            }
        }
        if (free_va) guest_free(free_va);
        ctx->eax = 0;
        ctx->esp += 4u;
        return 1;
    }

    uint32_t h = MEM_R32(ctx, ctx->esp + 4u);
    std::lock_guard<std::mutex> lock(g_audio_mutex);
    auto it = g_voices.find(h);

    if (strcmp(op, "Play") == 0) {
        if (it != g_voices.end()) {
            it->second.status = 1u;
            it->second.releasing = false;
            it->second.release_gain = 1.0f;
        }
        ctx->eax = 0;
    } else if (strcmp(op, "Stop") == 0) {
        if (it != g_voices.end()) {
            it->second.status = 0u;
            it->second.releasing = false;
            it->second.release_gain = 1.0f;
            it->second.play_frame_pos = 0.0;
        }
        ctx->eax = 0;
    } else if (strcmp(op, "Pause") == 0) {
        if (it != g_voices.end()) it->second.status = 2u;
        ctx->eax = 0;
    } else if (strcmp(op, "GetPlaybackStatus") == 0) {
        ctx->eax = (it != g_voices.end()) ? it->second.status : 0u;
    } else if (strcmp(op, "GetPlaybackPosition") == 0) {
        if (it != g_voices.end() && it->second.buf_size > 0) {
            uint32_t bpf = voice_bytes_per_frame(it->second);
            uint32_t byte_pos = ((uint32_t)it->second.play_frame_pos * bpf) % it->second.buf_size;
            ctx->eax = byte_pos;
        } else {
            ctx->eax = 0u;
        }
    } else if (strcmp(op, "SetPlaybackPosition") == 0) {
        if (it != g_voices.end()) {
            uint32_t byte_pos = MEM_R32(ctx, ctx->esp + 8u);
            uint32_t bpf = voice_bytes_per_frame(it->second);
            it->second.play_frame_pos = (double)(byte_pos / (bpf ? bpf : 4u));
        }
        ctx->eax = 0;
    } else if (strcmp(op, "SetUserData") == 0) {
        if (it != g_voices.end()) it->second.user_data = MEM_R32(ctx, ctx->esp + 8u);
        ctx->eax = 0;
    } else if (strcmp(op, "GetUserData") == 0) {
        ctx->eax = (it != g_voices.end()) ? it->second.user_data : 0u;
    } else if (strcmp(op, "SetSampleRate") == 0) {
        if (it != g_voices.end()) {
            uint32_t sr = MEM_R32(ctx, ctx->esp + 8u);
            if (sr >= 4000u && sr <= 192000u) it->second.sample_rate = sr;
        }
        ctx->eax = 0;
    } else if (strcmp(op, "SetLoopState") == 0) {
        if (it != g_voices.end()) it->second.looping = (int)MEM_R32(ctx, ctx->esp + 8u);
        ctx->eax = 0;
    } else if (strcmp(op, "SetStartLoopOffset") == 0) {
        if (it != g_voices.end()) it->second.start_loop = MEM_R32(ctx, ctx->esp + 8u);
        ctx->eax = 0;
    } else if (strcmp(op, "SetEndLoopOffset") == 0) {
        if (it != g_voices.end()) it->second.end_loop = MEM_R32(ctx, ctx->esp + 8u);
        ctx->eax = 0;
    } else if (strcmp(op, "SetEndOffset") == 0) {
        if (it != g_voices.end()) it->second.end_offset = MEM_R32(ctx, ctx->esp + 8u);
        ctx->eax = 0;
    } else if (strcmp(op, "SetChannelVolume") == 0) {
        if (it != g_voices.end()) {
            uint32_t ch = MEM_R32(ctx, ctx->esp + 8u);
            uint32_t vol = MEM_R32(ctx, ctx->esp + 12u);
            float g = std::clamp((float)((double)vol / 4294967295.0), 0.0f, 1.0f);
            if (ch == 0u) {
                it->second.gain_l = g;
                if (it->second.channels == 1u) it->second.gain_r = g;
            } else if (ch == 1u) {
                it->second.gain_r = g;
            }
        }
        ctx->eax = 0;
    } else if (strcmp(op, "SetSynthParam") == 0) {
        if (it != g_voices.end()) {
            uint32_t param = MEM_R32(ctx, ctx->esp + 8u);
            int32_t val = (int32_t)MEM_R32(ctx, ctx->esp + 12u);
            apply_synth_param(it->second, param, val);
        }
        ctx->eax = 0;
    } else if (strcmp(op, "SetSynthParamMultiple") == 0) {
        if (it != g_voices.end()) {
            uint32_t count = std::min<uint32_t>(MEM_R32(ctx, ctx->esp + 8u), 64u);
            uint32_t pairs_va = MEM_R32(ctx, ctx->esp + 12u);
            if (pairs_va) {
                for (uint32_t i = 0; i < count; ++i) {
                    uint32_t param = MEM_R32(ctx, pairs_va + i * 8u + 0u);
                    int32_t val = (int32_t)MEM_R32(ctx, pairs_va + i * 8u + 4u);
                    apply_synth_param(it->second, param, val);
                }
            }
        }
        ctx->eax = 0;
    } else if (strcmp(op, "SetSendRouting") == 0) {
        if (it != g_voices.end()) {
            uint32_t ch = MEM_R32(ctx, ctx->esp + 8u);
            uint32_t send_idx = MEM_R32(ctx, ctx->esp + 12u);
            uint32_t route = MEM_R32(ctx, ctx->esp + 16u);
            if (ch < 2u && send_idx < 7u) {
                it->second.send_route[ch][send_idx] = route;
                it->second.has_send_config = true;
            }
        }
        ctx->eax = 0;
    } else if (strcmp(op, "SetSendLevel") == 0) {
        if (it != g_voices.end()) {
            uint32_t ch = MEM_R32(ctx, ctx->esp + 8u);
            uint32_t send_idx = MEM_R32(ctx, ctx->esp + 12u);
            uint32_t level = MEM_R32(ctx, ctx->esp + 16u);
            if (ch < 2u && send_idx < 7u) {
                it->second.send_level[ch][send_idx] = std::clamp((float)((double)level / 4294967295.0), 0.0f, 1.0f);
                it->second.has_send_config = true;
            }
        }
        ctx->eax = 0;
    } else if (strcmp(op, "SetReleaseState") == 0) {
        if (it != g_voices.end()) {
            uint32_t st = MEM_R32(ctx, ctx->esp + 8u);
            if (st != 0u) {
                it->second.releasing = true;
            } else {
                it->second.releasing = false;
                it->second.release_gain = 1.0f;
            }
        }
        ctx->eax = 0;
    } else {
        /* SetGlobalEAXProperty, SetIOVolume, UpdateBuffer */
        ctx->eax = 0;
    }

    ctx->esp += 4u;
    return 1;
}
