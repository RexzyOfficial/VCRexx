// =============================================================================
// vcrexx_media.cpp — VCRexx MediaServer AudioRecord hook (manual post-boot)
//   Reuses exact VCRexx v2.0.3 DSP & ShadowHook libaudioclient.so hook:
//   - Direct orig_* calls + t_in_dsp nested guard (no STACK_SCOPE/CALL_PREV)
//   - pthread_mutex_trylock (never blocks audio thread)
//   - Lazy heap-allocated DspEngine (zero static C++ constructors/destructors)
//   - Zero SELinux file access inside mediaserver: root vcrexx-inject writes
//     live preset config directly into exported `g_vcx_media_cfg` via /proc/<pid>/mem.
// =============================================================================
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <sys/mman.h>

#include <android/log.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <pthread.h>
#include <unistd.h>

#include "vcx_dsp.h"
#include "vcx_micmask_dsp.h"
#include "vcx_formant_env.h"

#define TAG "VCRexxMedia"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

struct LiveCfg {
    int32_t enabled;
    float pitch;
    float formant_st;
    float hpf_hz;
    float chest_db;
    float pres_db;
    float air_db;
    float robot;
    float radio;
    float echo;
    float gain;
    float makeup;
    float gate;
    int32_t flatten;
    float flat_hz;
};

struct SharedCfg {
    uint32_t seq;
    uint32_t magic;
    LiveCfg cfg;
};

extern "C" {
// Exported for vcrexx-inject to update live via /proc/<pid>/mem
__attribute__((visibility("default")))
SharedCfg g_vcx_media_cfg = {
    0, 0x5643584DU, // "VCXM"
    {0, 1.0f, 0.0f, 75.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.00177828f, 0, 115.0f}
};
}

namespace {

struct AudioRecordBuffer {
    size_t frameCount;
    size_t size;
    void* raw;
    size_t sequence;
};

struct PeakingEq {
    float b0 = 1.f, b1 = 0.f, b2 = 0.f, a1 = 0.f, a2 = 0.f, z1 = 0.f, z2 = 0.f;
    void reset() { z1 = z2 = 0.f; }
    void set(float fs, float fc, float q, float gainDb) {
        if (std::fabs(gainDb) < 0.05f) {
            b0 = 1.f; b1 = b2 = a1 = a2 = 0.f;
            return;
        }
        fc = std::min(fc, 0.44f * fs);
        float A = std::pow(10.f, gainDb / 40.f);
        float w0 = 2.f * vcx::kPi * fc / fs;
        float c = cosf(w0), al = sinf(w0) / (2.f * q);
        float a0 = 1.f + al / A;
        b0 = (1.f + al * A) / a0;
        b1 = (-2.f * c) / a0;
        b2 = (1.f - al * A) / a0;
        a1 = (-2.f * c) / a0;
        a2 = (1.f - al / A) / a0;
    }
    inline float process(float x) {
        float y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

struct DspEngine {
    static constexpr int ECHO_BUF_SIZE = 32768;
    static constexpr int ECHO_BUF_MASK = ECHO_BUF_SIZE - 1;
    static constexpr int MAX_BLOCK = 2048;

    float cur_sr = 0.f;
    float last_formant = 999.f, last_hpf = -1.f;
    float last_chest = 999.f, last_pres = 999.f, last_air = 999.f;
    float last_gate = -1.f, last_pitch = -1.f, last_flat_hz = -1.f;
    bool last_flatten = false;

    vcx::VoiceGate voice_gate;
    mm::SolaPitchShifter sola;
    mm::FormantEnvShifter formant;
    mm::ZeroPhaseRobot robot_fx;
    mm::MegaphoneFx megaphone_fx;
    mm::TelephoneFx telephone_fx;
    mm::CaveReverbFx cave_fx;
    mm::SoftCompressor comp;
    mm::EnvelopeLimiter limiter;
    vcx::Biquad hpf_in, lpf_anti, radio_hp, radio_lp;
    PeakingEq eq_chest, eq_pres, eq_air;

    float echo_buf[ECHO_BUF_SIZE];
    int echo_w = 0;
    double mod_phase = 0.0;
    float gain_smooth = 1.0f, makeup_smooth = 1.0f;
    float work[MAX_BLOCK];

    DspEngine() { std::memset(echo_buf, 0, sizeof(echo_buf)); }

    void init_or_update(float sr, const LiveCfg& c) {
        if (std::fabs(sr - cur_sr) > 1.f) {
            cur_sr = sr;
            vcx::VoiceGate::Config gc;
            gc.absMin = c.gate;
            gc.floorGain = 0.0f;
            gc.openRatio = 3.0f;
            gc.closeRatio = 1.8f;
            gc.holdMs = 160.f;
            gc.lookaheadMs = 4.f;
            gc.learnMs = 0.f;
            gc.maxFloor = 0.015f;
            voice_gate.init(sr, gc);
            sola.init(sr);
            formant.init(sr, 20, 0.6);
            robot_fx.init(sr);
            megaphone_fx.init(sr);
            telephone_fx.init(sr);
            cave_fx.init(sr);
            comp.init(sr, -18.0f, 2.5f);
            limiter.init(sr);
            hpf_in.reset();
            float lpf_hz = std::fmin(0.44f * sr, (sr > 24000.f) ? 9500.f : 7000.f);
            lpf_anti.lowpass(sr, lpf_hz, 0.7071f);
            eq_chest.reset();
            eq_pres.reset();
            eq_air.reset();
            radio_hp.highpass(sr, 300.f, 0.9f);
            radio_lp.lowpass(sr, 3400.f, 0.9f);
            std::memset(echo_buf, 0, sizeof(echo_buf));
            echo_w = 0;
            last_formant = 999.f; last_hpf = -1.f;
            last_chest = 999.f; last_pres = 999.f; last_air = 999.f;
            last_gate = c.gate; last_pitch = -1.f; last_flat_hz = -1.f;
        } else if (std::fabs(c.gate - last_gate) > 0.0001f) {
            last_gate = c.gate;
            vcx::VoiceGate::Config gc;
            gc.absMin = c.gate;
            gc.floorGain = 0.0f;
            gc.openRatio = 3.0f;
            gc.closeRatio = 1.8f;
            gc.holdMs = 160.f;
            gc.lookaheadMs = 4.f;
            gc.learnMs = 0.f;
            gc.maxFloor = 0.015f;
            voice_gate.init(sr, gc);
        }

        const bool flat = (c.flatten != 0);
        if (std::fabs(c.formant_st - last_formant) > 0.01f ||
            std::fabs(c.pitch - last_pitch) > 0.005f ||
            flat != last_flatten ||
            std::fabs(c.flat_hz - last_flat_hz) > 0.5f) {
            bool fc = (flat != last_flatten);
            last_formant = c.formant_st;
            last_pitch = c.pitch;
            last_flatten = flat;
            last_flat_hz = c.flat_hz;
            sola.setRatio(c.pitch);
            if (flat) {
                formant.setSemitones(0.0f);
            } else {
                float pitch_st = 12.0f * std::log2(std::max(0.25f, c.pitch));
                formant.setSemitones(c.formant_st - pitch_st);
            }
            if (fc) {
                if (flat) {
                    robot_fx.reset();
                    megaphone_fx.reset();
                    telephone_fx.reset();
                    cave_fx.reset();
                } else {
                    sola.reset();
                    formant.reset();
                }
            }
        }

        if (std::fabs(c.hpf_hz - last_hpf) > 0.5f) {
            last_hpf = c.hpf_hz;
            hpf_in.highpass(sr, c.hpf_hz, 0.7071f);
        }
        if (std::fabs(c.chest_db - last_chest) > 0.05f) {
            last_chest = c.chest_db;
            eq_chest.set(sr, 210.f, 1.1f, c.chest_db);
        }
        if (std::fabs(c.pres_db - last_pres) > 0.05f) {
            last_pres = c.pres_db;
            eq_pres.set(sr, 2300.f, 1.0f, c.pres_db);
        }
        if (std::fabs(c.air_db - last_air) > 0.05f) {
            last_air = c.air_db;
            eq_air.set(sr, 4400.f, 1.2f, c.air_db);
        }
    }

    void process(void* buffer, size_t byte_count, float sr, const LiveCfg& c) {
        vcx::ScopedFlushToZero ftz;
        const float robot = std::min(c.robot, 0.25f);
        init_or_update(sr, c);

        int16_t* pcm = static_cast<int16_t*>(buffer);
        size_t total = byte_count / 2;
        size_t offset = 0;

        while (offset < total) {
            int n = static_cast<int>(std::min(total - offset, static_cast<size_t>(MAX_BLOCK)));
            for (int i = 0; i < n; ++i) {
                gain_smooth += 0.01f * (c.gain - gain_smooth);
                float x = (static_cast<float>(pcm[offset + i]) / 32768.0f) * gain_smooth;
                x = hpf_in.process(x);
                work[i] = voice_gate.process(x);
            }

            if (c.flatten) {
                if (c.flat_hz >= 350.f) cave_fx.process(work, n);
                else if (c.flat_hz >= 250.f) telephone_fx.process(work, n);
                else if (c.flat_hz >= 150.f) megaphone_fx.process(work, n);
                else robot_fx.process(work, n);
            } else {
                sola.process(work, work, n);
                formant.process(work, n);
            }

            int echo_delay = std::max(512, std::min(ECHO_BUF_SIZE - 1, static_cast<int>(sr * 0.22f)));
            for (int i = 0; i < n; ++i) {
                float y = lpf_anti.process(eq_air.process(eq_pres.process(eq_chest.process(work[i]))));
                if (robot > 0.01f) {
                    mod_phase += 2.0 * 3.14159265358979323846 * 65.0 / sr;
                    if (mod_phase > 2.0 * 3.14159265358979323846) mod_phase -= 2.0 * 3.14159265358979323846;
                    float mod = y * static_cast<float>(std::sin(mod_phase)) * 1.4f;
                    y = y * (1.0f - robot) + mod * robot;
                }
                if (c.radio > 0.01f) {
                    float bp = radio_lp.process(radio_hp.process(y));
                    float grit = std::tanh(bp * 1.7f) * 0.9f;
                    y = y * (1.0f - c.radio) + grit * c.radio;
                }
                if (c.echo > 0.01f) {
                    int r_idx = (echo_w - echo_delay) & ECHO_BUF_MASK;
                    float d = echo_buf[r_idx];
                    echo_buf[echo_w] = y + d * (0.32f * c.echo + 0.06f);
                    echo_w = (echo_w + 1) & ECHO_BUF_MASK;
                    y += d * (c.echo * 0.65f);
                } else {
                    echo_buf[echo_w] = 0.0f;
                    echo_w = (echo_w + 1) & ECHO_BUF_MASK;
                }
                y = comp.process(y);
                makeup_smooth += 0.01f * (c.makeup - makeup_smooth);
                float out = limiter.process(y * makeup_smooth);
                int v = static_cast<int>(out * 32767.0f);
                if (v > 32767) v = 32767;
                if (v < -32768) v = -32768;
                pcm[offset + i] = static_cast<int16_t>(v);
            }
            offset += n;
        }
    }
};

static pthread_mutex_t g_dsp_mutex = PTHREAD_MUTEX_INITIALIZER;
static DspEngine* g_engine = nullptr;
static LiveCfg g_cached_cfg = {0, 1.0f, 0.0f, 75.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.00177828f, 0, 115.0f};
static int64_t g_last_cfg_check_ms = 0;
static float g_last_sr = 16000.f;
static int g_hooks_installed = 0;
static int g_dbg_calls[4] = {0, 0, 0, 0};
static int g_dbg_skips = 0;
static thread_local bool t_in_dsp = false;

static inline int64_t now_ns() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

static void maybe_refresh_cfg() {
    int64_t t = now_ns() / 1000000LL;
    if (t - g_last_cfg_check_ms < 100) return;
    g_last_cfg_check_ms = t;

    for (int tries = 0; tries < 4; ++tries) {
        uint32_t s1 = __atomic_load_n(&g_vcx_media_cfg.seq, __ATOMIC_ACQUIRE);
        if (s1 & 1U) continue;
        LiveCfg tmp = g_vcx_media_cfg.cfg;
        uint32_t s2 = __atomic_load_n(&g_vcx_media_cfg.seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) {
            g_cached_cfg = tmp;
            return;
        }
    }
}

static void process_pcm16_buffer(void* buffer, size_t byte_count, float real_sr, int tag) {
    if (!buffer || byte_count < 2 || byte_count > 131072) return;
    if (pthread_mutex_trylock(&g_dsp_mutex) != 0) {
        int k = __atomic_add_fetch(&g_dbg_skips, 1, __ATOMIC_RELAXED);
        if (k <= 3 || k % 200 == 0) LOGW("dsp busy, skipped buffer (skips=%d tag=%d)", k, tag);
        return;
    }
    maybe_refresh_cfg();
    if (!g_cached_cfg.enabled) {
        pthread_mutex_unlock(&g_dsp_mutex);
        return;
    }
    if (!g_engine) {
        g_engine = new DspEngine();
    }
    const float sr = (real_sr >= 8000.f && real_sr <= 48000.f) ? real_sr : 16000.f;
    g_last_sr = sr;
    const int64_t t0 = now_ns();
    g_engine->process(buffer, byte_count, sr, g_cached_cfg);
    const int64_t dt_us = (now_ns() - t0) / 1000;
    pthread_mutex_unlock(&g_dsp_mutex);

    int n = __atomic_add_fetch(&g_dbg_calls[tag & 3], 1, __ATOMIC_RELAXED);
    const int64_t audio_us = static_cast<int64_t>(byte_count / 2) * 1000000LL / static_cast<int64_t>(sr);
    if (n <= 3 || n % 200 == 0 || dt_us > audio_us) {
        LOGI("mediaserver dsp tag=%d n=%d bytes=%zu sr=%.0f dt_us=%lld audio_us=%lld%s",
             tag, n, byte_count, sr, (long long)dt_us, (long long)audio_us,
             dt_us > audio_us ? " SLOW(>realtime)" : "");
    }
}

using AudioRecordReadFn = ssize_t (*)(void* thiz, void* buffer, size_t userSize, bool blocking);
using ObtainBufferTsFn  = int32_t (*)(void* thiz, AudioRecordBuffer* audioBuffer,
                                      const struct timespec* requested,
                                      struct timespec* elapsed, size_t* nonContig);
using ObtainBufferMsFn  = int32_t (*)(void* thiz, AudioRecordBuffer* audioBuffer,
                                      int32_t waitCount, size_t* nonContig);
using GetSampleRateFn   = uint32_t (*)(const void* thiz);

static AudioRecordReadFn orig_read = nullptr;
static ObtainBufferTsFn  orig_obtain_ts = nullptr;
static ObtainBufferMsFn  orig_obtain_ms = nullptr;
static GetSampleRateFn   fn_get_sr = nullptr;

static inline float query_sr(const void* thiz) {
    if (fn_get_sr && thiz) {
        uint32_t sr = fn_get_sr(thiz);
        if (sr >= 8000 && sr <= 48000) return static_cast<float>(sr);
    }
    return (g_last_sr >= 8000.f && g_last_sr <= 48000.f) ? g_last_sr : 16000.f;
}

static ssize_t proxy_read(void* thiz, void* buffer, size_t userSize, bool blocking) {
    const bool nested = t_in_dsp;
    t_in_dsp = true;
    if (!orig_read) { t_in_dsp = nested; return -1; }
    ssize_t ret = orig_read(thiz, buffer, userSize, blocking);
    t_in_dsp = nested;
    if (!nested && ret >= 2 && buffer)
        process_pcm16_buffer(buffer, static_cast<size_t>(ret), query_sr(thiz), 0);
    return ret;
}

static int32_t proxy_obtain_ts(void* thiz, AudioRecordBuffer* ab,
                               const struct timespec* req, struct timespec* el, size_t* nc) {
    const bool nested = t_in_dsp;
    t_in_dsp = true;
    if (!orig_obtain_ts) { t_in_dsp = nested; return -1; }
    int32_t st = orig_obtain_ts(thiz, ab, req, el, nc);
    t_in_dsp = nested;
    if (!nested && st == 0 && ab && ab->raw && ab->size >= 2)
        process_pcm16_buffer(ab->raw, ab->size, query_sr(thiz), 1);
    return st;
}

static int32_t proxy_obtain_ms(void* thiz, AudioRecordBuffer* ab, int32_t wc, size_t* nc) {
    const bool nested = t_in_dsp;
    t_in_dsp = true;
    if (!orig_obtain_ms) { t_in_dsp = nested; return -1; }
    int32_t st = orig_obtain_ms(thiz, ab, wc, nc);
    t_in_dsp = nested;
    if (!nested && st == 0 && ab && ab->raw && ab->size >= 2)
        process_pcm16_buffer(ab->raw, ab->size, query_sr(thiz), 2);
    return st;
}

#if defined(__arm__)
static constexpr const char* kSymRead  = "_ZN7android11AudioRecord4readEPvjb";
static constexpr const char* kSymObtTs = "_ZN7android11AudioRecord12obtainBufferEPNS0_6BufferEPK8timespecPS3_Pj";
static constexpr const char* kSymObtMs = "_ZN7android11AudioRecord12obtainBufferEPNS0_6BufferEiPj";
using ElfDyn = Elf32_Dyn;
using ElfSym = Elf32_Sym;
using ElfRel = Elf32_Rel;
#define VCX_R_SYM(i) ELF32_R_SYM(i)
#else
static constexpr const char* kSymRead  = "_ZN7android11AudioRecord4readEPvmb";
static constexpr const char* kSymObtTs = "_ZN7android11AudioRecord12obtainBufferEPNS0_6BufferEPK8timespecPS3_Pm";
static constexpr const char* kSymObtMs = "_ZN7android11AudioRecord12obtainBufferEPNS0_6BufferEiPm";
using ElfDyn = Elf64_Dyn;
using ElfSym = Elf64_Sym;
using ElfRel = Elf64_Rela;
#define VCX_R_SYM(i) ELF64_R_SYM(i)
#endif

static bool patch_got_slot(void** slot, void* new_fn, void** orig_out) {
    long page_sz = sysconf(_SC_PAGESIZE);
    if (page_sz <= 0) page_sz = 4096;
    uintptr_t addr = reinterpret_cast<uintptr_t>(slot);
    uintptr_t page = addr & ~(static_cast<uintptr_t>(page_sz) - 1);
    if (mprotect(reinterpret_cast<void*>(page), static_cast<size_t>(page_sz),
                 PROT_READ | PROT_WRITE) != 0) {
        return false;
    }
    if (orig_out && !*orig_out) {
        *orig_out = *slot;
    }
    *slot = new_fn;
    return true;
}

struct GotCtx {
    int count;
};

static int got_iterate_cb(struct dl_phdr_info* info, size_t, void* data) {
    if (!info || !info->dlpi_name) return 0;
    // Skip self, libaudioclient (provider), and kernel vdso/empty names
    if (info->dlpi_name[0] == '\0' ||
        std::strstr(info->dlpi_name, "libvcrexx_media.so") ||
        std::strstr(info->dlpi_name, "libaudioclient.so") ||
        std::strstr(info->dlpi_name, "vdso")) {
        return 0;
    }

    uintptr_t base = static_cast<uintptr_t>(info->dlpi_addr);
    const ElfDyn* dyn = nullptr;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) {
            dyn = reinterpret_cast<const ElfDyn*>(base + info->dlpi_phdr[i].p_vaddr);
            break;
        }
    }
    if (!dyn) return 0;

    uintptr_t jmprel = 0, symtab = 0, strtab = 0, rel_addr = 0;
    size_t pltrelsz = 0, relsz = 0;
    for (const ElfDyn* d = dyn; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
            case DT_JMPREL:   jmprel = d->d_un.d_ptr; break;
            case DT_PLTRELSZ: pltrelsz = d->d_un.d_val; break;
            case DT_SYMTAB:   symtab = d->d_un.d_ptr; break;
            case DT_STRTAB:   strtab = d->d_un.d_ptr; break;
#if defined(__arm__)
            case DT_REL:      rel_addr = d->d_un.d_ptr; break;
            case DT_RELSZ:    relsz = d->d_un.d_val; break;
#else
            case DT_RELA:     rel_addr = d->d_un.d_ptr; break;
            case DT_RELASZ:   relsz = d->d_un.d_val; break;
#endif
        }
    }
    if (!symtab || !strtab) return 0;
    const ElfSym* syms = reinterpret_cast<const ElfSym*>(symtab < base ? base + symtab : symtab);
    const char* strs   = reinterpret_cast<const char*>(strtab < base ? base + strtab : strtab);

    auto scan_table = [&](uintptr_t tbl_ptr, size_t tbl_bytes) {
        if (!tbl_ptr || tbl_bytes < sizeof(ElfRel)) return;
        const ElfRel* rels = reinterpret_cast<const ElfRel*>(tbl_ptr < base ? base + tbl_ptr : tbl_ptr);
        size_t n = tbl_bytes / sizeof(ElfRel);
        GotCtx* ctx = static_cast<GotCtx*>(data);
        for (size_t i = 0; i < n; ++i) {
            uint32_t sidx = VCX_R_SYM(rels[i].r_info);
            if (sidx == 0) continue;
            const char* name = strs + syms[sidx].st_name;
            void** slot = reinterpret_cast<void**>(base + rels[i].r_offset);
            if (std::strcmp(name, kSymRead) == 0) {
                if (patch_got_slot(slot, reinterpret_cast<void*>(proxy_read),
                                   reinterpret_cast<void**>(&orig_read))) {
                    ctx->count++;
                    LOGI("GOT hooked read in %s", info->dlpi_name);
                }
            } else if (std::strcmp(name, kSymObtTs) == 0) {
                if (patch_got_slot(slot, reinterpret_cast<void*>(proxy_obtain_ts),
                                   reinterpret_cast<void**>(&orig_obtain_ts))) {
                    ctx->count++;
                    LOGI("GOT hooked obtainBuffer(ts) in %s", info->dlpi_name);
                }
            } else if (std::strcmp(name, kSymObtMs) == 0) {
                if (patch_got_slot(slot, reinterpret_cast<void*>(proxy_obtain_ms),
                                   reinterpret_cast<void**>(&orig_obtain_ms))) {
                    ctx->count++;
                    LOGI("GOT hooked obtainBuffer(ms) in %s", info->dlpi_name);
                }
            }
        }
    };

    scan_table(jmprel, pltrelsz);
    scan_table(rel_addr, relsz);
    return 0;
}

using OnMoreDataFn = size_t (*)(void* thiz, const AudioRecordBuffer* ab);
static OnMoreDataFn orig_on_more_data = nullptr;
static OnMoreDataFn orig_on_more_data_thunk = nullptr;

// Helper: query sample rate safely from AudioRecord::Buffer? Not stored in Buffer,
// so keep last known SR or default 44100 Hz (standard MediaRecorder/IG VN) —
// we also log frameCount/size on first calls so we can verify exact SR.
static size_t handle_on_more_data(void* thiz, const AudioRecordBuffer* ab, OnMoreDataFn orig_fn, int tag) {
    if (!t_in_dsp && ab && ab->raw && ab->size >= 2) {
        t_in_dsp = true;
        process_pcm16_buffer(ab->raw, ab->size, 44100.f, tag);
        t_in_dsp = false;
    }
    return orig_fn ? orig_fn(thiz, ab) : 0;
}

static size_t proxy_on_more_data(void* thiz, const AudioRecordBuffer* ab) {
    return handle_on_more_data(thiz, ab, orig_on_more_data, 3);
}

static size_t proxy_on_more_data_thunk(void* thiz, const AudioRecordBuffer* ab) {
    return handle_on_more_data(thiz, ab, orig_on_more_data_thunk, 3);
}

static int patch_vtable_slots(void** vtable, size_t max_slots,
                              void* target_fn, void* new_fn, void** orig_out,
                              const char* label) {
    if (!vtable || !target_fn) return 0;
    int patched = 0;
    for (size_t i = 0; i < max_slots; ++i) {
        if (vtable[i] == target_fn) {
            if (patch_got_slot(&vtable[i], new_fn, orig_out)) {
                LOGI("vtable patched %s at slot[%zu]", label, i);
                patched++;
            }
        }
    }
    return patched;
}

static void install_hooks() {
    if (__atomic_exchange_n(&g_hooks_installed, 1, __ATOMIC_ACQ_REL) != 0) return;

    void* h_audio = dlopen("libaudioclient.so", RTLD_NOLOAD);
    if (!h_audio) h_audio = dlopen("libaudioclient.so", RTLD_LAZY);
    if (h_audio) {
        fn_get_sr = reinterpret_cast<GetSampleRateFn>(
            dlsym(h_audio, "_ZNK7android11AudioRecord16getHalSampleRateEv"));
        if (!fn_get_sr) {
            fn_get_sr = reinterpret_cast<GetSampleRateFn>(
                dlsym(h_audio, "_ZNK7android11AudioRecord13getSampleRateEv"));
        }
    }

    int vcount = 0;
    void* h_sf = dlopen("libstagefright.so", RTLD_NOLOAD);
    if (!h_sf) h_sf = dlopen("libstagefright.so", RTLD_LAZY);
    if (h_sf) {
        void* fn_main  = dlsym(h_sf, "_ZN7android11AudioSource10onMoreDataERKNS_11AudioRecord6BufferE");
        void* fn_thunk = dlsym(h_sf, "_ZThn8_N7android11AudioSource10onMoreDataERKNS_11AudioRecord6BufferE");
        void* vt_main  = dlsym(h_sf, "_ZTVN7android11AudioSourceE");
        void* vt_cb    = dlsym(h_sf, "_ZTCN7android11AudioSourceE8_NS_11AudioRecord20IAudioRecordCallbackE");

        LOGI("stagefright syms: main=%p thunk=%p vt_main=%p vt_cb=%p",
             fn_main, fn_thunk, vt_main, vt_cb);

        if (vt_main) {
            vcount += patch_vtable_slots(reinterpret_cast<void**>(vt_main), 40,
                                         fn_main, reinterpret_cast<void*>(proxy_on_more_data),
                                         reinterpret_cast<void**>(&orig_on_more_data),
                                         "AudioSource::onMoreData(vt_main)");
            vcount += patch_vtable_slots(reinterpret_cast<void**>(vt_main), 40,
                                         fn_thunk, reinterpret_cast<void*>(proxy_on_more_data_thunk),
                                         reinterpret_cast<void**>(&orig_on_more_data_thunk),
                                         "AudioSource::onMoreData_thunk(vt_main)");
        }
        if (vt_cb) {
            vcount += patch_vtable_slots(reinterpret_cast<void**>(vt_cb), 24,
                                         fn_main, reinterpret_cast<void*>(proxy_on_more_data),
                                         reinterpret_cast<void**>(&orig_on_more_data),
                                         "AudioSource::onMoreData(vt_cb)");
            vcount += patch_vtable_slots(reinterpret_cast<void**>(vt_cb), 24,
                                         fn_thunk, reinterpret_cast<void*>(proxy_on_more_data_thunk),
                                         reinterpret_cast<void**>(&orig_on_more_data_thunk),
                                         "AudioSource::onMoreData_thunk(vt_cb)");
        }
    }

    GotCtx ctx{0};
    dl_iterate_phdr(got_iterate_cb, &ctx);
    LOGI("mediaserver hooks installed: vtable=%d got=%d (fn_get_sr=%p)",
         vcount, ctx.count, reinterpret_cast<void*>(fn_get_sr));
}

}  // namespace

static void* vcx_media_init_thread(void*) {
    usleep(50000);
    install_hooks();
    return nullptr;
}

__attribute__((constructor))
static void vcx_media_ctor() {
    pthread_t th;
    if (pthread_create(&th, nullptr, vcx_media_init_thread, nullptr) == 0) {
        pthread_detach(th);
    }
}
