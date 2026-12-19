#include <jni.h>
#include <dlfcn.h>
#include <android/log.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <elf.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <cstdio>
#include <ctime>

#include "vcx_dsp.h"
#include "vcx_micmask_dsp.h"
#include "vcx_formant_env.h"

#define TAG "VCRexxNative"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

typedef int (*HookFunType)(void *func, void *replace, void **backup);
typedef int (*UnhookFunType)(void *func);
typedef void (*NativeOnModuleLoaded)(const char *name, void *handle);

typedef struct {
    uint32_t version;
    HookFunType hook_func;
    UnhookFunType unhook_func;
} NativeAPIEntries;

struct AudioRecordBuffer {
    size_t frameCount;
    size_t size;
    void *raw;
    size_t sequence;
};

static HookFunType g_hook_func = nullptr;
static std::atomic<bool> g_hooked{false};
static std::atomic<bool> g_logged_read{false};
static std::atomic<bool> g_logged_obtain1{false};
static std::atomic<bool> g_logged_obtain2{false};

// Live DSP params synced from Kotlin RemotePrefs via JNI
static std::atomic<bool> g_enabled{false};
static std::atomic<float> g_pitch{1.0f};
static std::atomic<float> g_formant_st{0.0f};
static std::atomic<float> g_hpf_hz{75.0f};
static std::atomic<float> g_chest_db{0.0f};
static std::atomic<float> g_pres_db{0.0f};
static std::atomic<float> g_air_db{0.0f};
static std::atomic<float> g_robot{0.0f};
static std::atomic<float> g_radio{0.0f};
static std::atomic<float> g_echo{0.0f};
static std::atomic<float> g_gain{1.0f};
static std::atomic<float> g_makeup{1.0f};
static std::atomic<float> g_gate{0.00177828f}; // -55 dBFS
static std::atomic<bool> g_flatten{false};
static std::atomic<float> g_flat_hz{115.0f};

static thread_local bool t_in_dsp = false;

// RBJ Peaking EQ helper (for chest 210 Hz, presence 2.3 kHz, air 4.4 kHz)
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

// Static DSP instances (ZERO heap allocation inside audio callback)
static std::mutex g_dsp_mutex;
static float g_cur_sr = 0.f;
static float g_last_formant = 999.f;
static float g_last_hpf = -1.f;
static float g_last_chest = 999.f;
static float g_last_pres = 999.f;
static float g_last_air = 999.f;
static float g_last_gate = -1.f;
static float g_last_pitch = -1.f;
static bool g_last_flatten = false;
static float g_last_flat_hz = -1.f;

static vcx::VoiceGate g_voice_gate;
static vcx::PsolaShifter g_psola;
static mm::SolaPitchShifter g_sola;
static mm::FormantEnvShifter g_formant;
static mm::ZeroPhaseRobot g_robot_fx;
static mm::MegaphoneFx g_megaphone_fx;
static mm::TelephoneFx g_telephone_fx;
static mm::CaveReverbFx g_cave_fx;
static mm::SoftCompressor g_comp;
static mm::EnvelopeLimiter g_limiter;
static vcx::Biquad g_hpf_in;
static vcx::Biquad g_lpf_anti;
static vcx::Biquad g_radio_hp;
static vcx::Biquad g_radio_lp;
static PeakingEq g_eq_chest;
static PeakingEq g_eq_pres;
static PeakingEq g_eq_air;

static constexpr int ECHO_BUF_SIZE = 32768;
static constexpr int ECHO_BUF_MASK = ECHO_BUF_SIZE - 1;
static float g_echo_buf[ECHO_BUF_SIZE] = {0};
static int g_echo_w = 0;
static double g_mod_phase = 0.0;
static float g_gain_smooth = 1.0f;
static float g_makeup_smooth = 1.0f;

static constexpr int MAX_BLOCK = 2048;
static float g_work[MAX_BLOCK];

static inline float soft_limit(float x) {
    float a = std::fabs(x);
    if (a <= 0.78f) return x;
    float over = (a - 0.78f) / 0.22f;
    float comp = 0.78f + 0.20f * std::tanh(over);
    return (x >= 0.f) ? comp : -comp;
}

static void init_or_update_dsp(
        float sr, float pitch, float formant_st, float hpf_hz,
        float chest_db, float pres_db, float air_db,
        float gate_min, bool flatten, float flat_hz) {
    if (std::fabs(sr - g_cur_sr) > 1.f) {
        g_cur_sr = sr;
        vcx::VoiceGate::Config gc;
        gc.absMin = gate_min;
        gc.floorGain = 0.0f;   // TRUE silence when gate is closed
        gc.openRatio = 3.0f;
        gc.closeRatio = 1.8f;
        gc.holdMs = 160.f;
        gc.lookaheadMs = 4.f;
        gc.learnMs = 0.f;
        gc.maxFloor = 0.015f;
        g_voice_gate.init(sr, gc);
        g_psola.init(sr, 65.f, 520.f);
        g_sola.init(sr);
        g_formant.init(sr, 20, 0.6);
        g_robot_fx.init(sr);
        g_megaphone_fx.init(sr);
        g_telephone_fx.init(sr);
        g_cave_fx.init(sr);
        g_comp.init(sr, -18.0f, 2.5f);
        g_limiter.init(sr);
        g_hpf_in.reset();
        float lpf_hz = std::fmin(0.44f * sr, (sr > 24000.f) ? 9500.f : 7000.f);
        g_lpf_anti.lowpass(sr, lpf_hz, 0.7071f);
        g_eq_chest.reset();
        g_eq_pres.reset();
        g_eq_air.reset();
        g_radio_hp.highpass(sr, 300.f, 0.9f);
        g_radio_lp.lowpass(sr, 3400.f, 0.9f);
        std::memset(g_echo_buf, 0, sizeof(g_echo_buf));
        g_echo_w = 0;
        g_last_formant = 999.f;
        g_last_hpf = -1.f;
        g_last_chest = 999.f;
        g_last_pres = 999.f;
        g_last_air = 999.f;
        g_last_gate = gate_min;
        g_last_pitch = -1.f;
        g_last_flat_hz = -1.f;
        LOGI("Initialized Hybrid DSP (SOLA + FormantEnv 20-iter + Robot PSOLA) for sr=%.0f Hz (fmt_lat=%.1f ms)", sr, g_formant.latencyMs());
    } else if (std::fabs(gate_min - g_last_gate) > 0.0001f) {
        g_last_gate = gate_min;
        vcx::VoiceGate::Config gc;
        gc.absMin = gate_min;
        gc.floorGain = 0.0f;
        gc.openRatio = 3.0f;
        gc.closeRatio = 1.8f;
        gc.holdMs = 160.f;
        gc.lookaheadMs = 4.f;
        gc.learnMs = 0.f;
        gc.maxFloor = 0.015f;
        g_voice_gate.init(sr, gc);
    }

    if (std::fabs(formant_st - g_last_formant) > 0.01f ||
        std::fabs(pitch - g_last_pitch) > 0.005f ||
        flatten != g_last_flatten ||
        std::fabs(flat_hz - g_last_flat_hz) > 0.5f) {
        bool flatten_changed = (flatten != g_last_flatten);
        g_last_formant = formant_st;
        g_last_pitch = pitch;
        g_last_flatten = flatten;
        g_last_flat_hz = flat_hz;
        float rf = std::pow(2.0f, formant_st / 12.0f);
        g_psola.setParams(pitch, rf, flatten ? 1.0f : 0.0f, flat_hz);
        g_sola.setRatio(pitch);
        if (flatten) {
            g_formant.setSemitones(0.0f);
        } else {
            float pitch_st = 12.0f * std::log2(std::max(0.25f, pitch));
            g_formant.setSemitones(formant_st - pitch_st);
        }
        if (flatten_changed) {
            if (flatten) {
                g_robot_fx.reset();
                g_megaphone_fx.reset();
                g_telephone_fx.reset();
                g_cave_fx.reset();
            } else {
                g_sola.reset();
                g_formant.reset();
            }
        }
    }

    if (std::fabs(hpf_hz - g_last_hpf) > 0.5f) {
        g_last_hpf = hpf_hz;
        g_hpf_in.highpass(sr, hpf_hz, 0.7071f);
    }

    if (std::fabs(chest_db - g_last_chest) > 0.05f) {
        g_last_chest = chest_db;
        g_eq_chest.set(sr, 210.f, 1.1f, chest_db);
    }
    if (std::fabs(pres_db - g_last_pres) > 0.05f) {
        g_last_pres = pres_db;
        g_eq_pres.set(sr, 2300.f, 1.0f, pres_db);
    }
    if (std::fabs(air_db - g_last_air) > 0.05f) {
        g_last_air = air_db;
        g_eq_air.set(sr, 4400.f, 1.2f, air_db);
    }
}

static void process_pcm16_buffer(void *buffer, size_t byte_count, float real_sr) {
    if (!buffer || byte_count < 2 || byte_count > 131072) return;
    if (!g_enabled.load(std::memory_order_relaxed)) return;

    vcx::ScopedFlushToZero ftz;

    int16_t *pcm = static_cast<int16_t *>(buffer);
    size_t total = byte_count / 2;
    float pitch      = g_pitch.load(std::memory_order_relaxed);
    float formant_st = g_formant_st.load(std::memory_order_relaxed);
    float hpf_hz     = g_hpf_hz.load(std::memory_order_relaxed);
    float chest_db   = g_chest_db.load(std::memory_order_relaxed);
    float pres_db    = g_pres_db.load(std::memory_order_relaxed);
    float air_db     = g_air_db.load(std::memory_order_relaxed);
    float robot      = std::min(g_robot.load(std::memory_order_relaxed), 0.25f); // capped for clarity
    float radio      = g_radio.load(std::memory_order_relaxed);
    float echo       = g_echo.load(std::memory_order_relaxed);
    float gain       = g_gain.load(std::memory_order_relaxed);
    float makeup     = g_makeup.load(std::memory_order_relaxed);
    float gate       = g_gate.load(std::memory_order_relaxed);
    bool flat        = g_flatten.load(std::memory_order_relaxed);
    float flat_hz    = g_flat_hz.load(std::memory_order_relaxed);
    float sr         = (real_sr >= 8000.f && real_sr <= 48000.f) ? real_sr : 16000.0f;

    std::lock_guard<std::mutex> lock(g_dsp_mutex);
    init_or_update_dsp(sr, pitch, formant_st, hpf_hz, chest_db, pres_db, air_db, gate, flat, flat_hz);

    size_t offset = 0;
    while (offset < total) {
        int n = static_cast<int>(std::min(total - offset, static_cast<size_t>(MAX_BLOCK)));

        // 1. int16 -> float, smooth mic gain -> HPF -> VoiceGate (true silence floor)
        for (int i = 0; i < n; ++i) {
            g_gain_smooth += 0.01f * (gain - g_gain_smooth);
            float x = (static_cast<float>(pcm[offset + i]) / 32768.0f) * g_gain_smooth;
            x = g_hpf_in.process(x);
            g_work[i] = g_voice_gate.process(x);
        }

        // 2. Hybrid shifter: Robot (flatten=true) stays on PSOLA, all others use MicMask SOLA
        if (flat) {
            if (flat_hz >= 350.f) {
                g_cave_fx.process(g_work, n);
            } else if (flat_hz >= 250.f) {
                g_telephone_fx.process(g_work, n);
            } else if (flat_hz >= 150.f) {
                g_megaphone_fx.process(g_work, n);
            } else {
                g_robot_fx.process(g_work, n);
            }
        } else {
            g_sola.process(g_work, g_work, n);
            g_formant.process(g_work, n);
        }

        // 3. EQ bank -> anti-hiss LPF -> parallel ring mod -> parallel radio -> echo -> soft limiter
        int echo_delay = static_cast<int>(sr * 0.22f);
        if (echo_delay < 512) echo_delay = 512;
        if (echo_delay >= ECHO_BUF_SIZE) echo_delay = ECHO_BUF_SIZE - 1;

        for (int i = 0; i < n; ++i) {
            float y = g_eq_chest.process(g_work[i]);
            y = g_eq_pres.process(y);
            y = g_eq_air.process(y);
            y = g_lpf_anti.process(y);

            // Parallel subtle ring modulator (keeps speech intelligible)
            if (robot > 0.01f) {
                g_mod_phase += 2.0 * 3.14159265358979323846 * 65.0 / sr;
                if (g_mod_phase > 2.0 * 3.14159265358979323846) {
                    g_mod_phase -= 2.0 * 3.14159265358979323846;
                }
                float mod = y * static_cast<float>(std::sin(g_mod_phase)) * 1.4f;
                y = y * (1.0f - robot) + mod * robot;
            }

            // Parallel radio bandpass
            if (radio > 0.01f) {
                float bp = g_radio_lp.process(g_radio_hp.process(y));
                float grit = std::tanh(bp * 1.7f) * 0.9f;
                y = y * (1.0f - radio) + grit * radio;
            }

            // Echo
            if (echo > 0.01f) {
                int r_idx = (g_echo_w - echo_delay) & ECHO_BUF_MASK;
                float d = g_echo_buf[r_idx];
                g_echo_buf[g_echo_w] = y + d * (0.32f * echo + 0.06f);
                g_echo_w = (g_echo_w + 1) & ECHO_BUF_MASK;
                y += d * (echo * 0.65f);
            } else {
                g_echo_buf[g_echo_w] = 0.0f;
                g_echo_w = (g_echo_w + 1) & ECHO_BUF_MASK;
            }

            // MicMask SoftCompressor -> smooth makeup gain -> EnvelopeLimiter + C1 softClip
            y = g_comp.process(y);
            g_makeup_smooth += 0.01f * (makeup - g_makeup_smooth);
            float out = g_limiter.process(y * g_makeup_smooth);
            int v = static_cast<int>(out * 32767.0f);
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            pcm[offset + i] = static_cast<int16_t>(v);
        }

        offset += n;
    }
}

using AudioRecordReadFn = ssize_t (*)(void *thiz, void *buffer, size_t userSize, bool blocking);
using ObtainBufferTsFn = int32_t (*)(void *thiz, AudioRecordBuffer *audioBuffer,
                                     const struct timespec *requested,
                                     struct timespec *elapsed, size_t *nonContig);
using ObtainBufferMsFn = int32_t (*)(void *thiz, AudioRecordBuffer *audioBuffer,
                                     int32_t waitCount, size_t *nonContig);
using GetSampleRateFn = uint32_t (*)(const void *thiz);

static AudioRecordReadFn orig_read = nullptr;
static ObtainBufferTsFn orig_obtain_ts = nullptr;
static ObtainBufferMsFn orig_obtain_ms = nullptr;
static GetSampleRateFn fn_get_sample_rate = nullptr;

static inline float query_sample_rate(const void *thiz) {
    if (fn_get_sample_rate && thiz) {
        uint32_t sr = fn_get_sample_rate(thiz);
        if (sr >= 8000 && sr <= 48000) {
            return static_cast<float>(sr);
        }
    }
    // Stable fallback: keep current rate if already initialized, else 16 kHz (never flip on chunk size!)
    return (g_cur_sr >= 8000.f && g_cur_sr <= 48000.f) ? g_cur_sr : 16000.0f;
}

static ssize_t hooked_read(void *thiz, void *buffer, size_t userSize, bool blocking) {
    if (!orig_read) return -1;
    bool prev = t_in_dsp;
    t_in_dsp = true;
    ssize_t ret = orig_read(thiz, buffer, userSize, blocking);
    t_in_dsp = prev;
    if (ret >= 2 && buffer != nullptr) {
        float sr = query_sample_rate(thiz);
        if (!g_logged_read.exchange(true)) {
            LOGI("AudioRecord::read FIRED! bytes=%zd sr=%.0f enabled=%d pitch=%.2f",
                 ret, sr, g_enabled.load() ? 1 : 0, g_pitch.load());
        }
        process_pcm16_buffer(buffer, static_cast<size_t>(ret), sr);
    }
    return ret;
}

static int32_t hooked_obtain_ts(void *thiz, AudioRecordBuffer *audioBuffer,
                                const struct timespec *requested,
                                struct timespec *elapsed, size_t *nonContig) {
    if (!orig_obtain_ts) return -1;
    int32_t status = orig_obtain_ts(thiz, audioBuffer, requested, elapsed, nonContig);
    if (!t_in_dsp && status == 0 && audioBuffer && audioBuffer->raw && audioBuffer->size >= 2) {
        float sr = query_sample_rate(thiz);
        if (!g_logged_obtain1.exchange(true)) {
            LOGI("AudioRecord::obtainBuffer(ts) FIRED! frames=%zu bytes=%zu sr=%.0f enabled=%d pitch=%.2f",
                 audioBuffer->frameCount, audioBuffer->size, sr, g_enabled.load() ? 1 : 0, g_pitch.load());
        }
        process_pcm16_buffer(audioBuffer->raw, audioBuffer->size, sr);
    }
    return status;
}

static int32_t hooked_obtain_ms(void *thiz, AudioRecordBuffer *audioBuffer,
                                int32_t waitCount, size_t *nonContig) {
    if (!orig_obtain_ms) return -1;
    int32_t status = orig_obtain_ms(thiz, audioBuffer, waitCount, nonContig);
    if (!t_in_dsp && status == 0 && audioBuffer && audioBuffer->raw && audioBuffer->size >= 2) {
        float sr = query_sample_rate(thiz);
        if (!g_logged_obtain2.exchange(true)) {
            LOGI("AudioRecord::obtainBuffer(ms) FIRED! frames=%zu bytes=%zu sr=%.0f enabled=%d pitch=%.2f",
                 audioBuffer->frameCount, audioBuffer->size, sr, g_enabled.load() ? 1 : 0, g_pitch.load());
        }
        process_pcm16_buffer(audioBuffer->raw, audioBuffer->size, sr);
    }
    return status;
}

static uintptr_t find_lib_base(const char *lib_substr) {
    FILE *fp = fopen("/proc/self/maps", "r");
    if (!fp) return 0;
    char line[512];
    uintptr_t best = 0;
    while (fgets(line, sizeof(line), fp)) {
        if (!strstr(line, lib_substr)) continue;
        unsigned long start = 0, offset = 0;
        if (sscanf(line, "%lx-%*lx %*4s %lx", &start, &offset) == 2 && offset == 0) {
            best = static_cast<uintptr_t>(start);
            break;
        }
    }
    fclose(fp);
    return best;
}

static uintptr_t find_elf_sym_offset(const char *path, const char *target_sym) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size < 64) {
        close(fd);
        return 0;
    }
    void *map = mmap(nullptr, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return 0;

    uintptr_t result = 0;
    auto *base = static_cast<const uint8_t *>(map);

#if defined(__arm__)
    auto *ehdr = reinterpret_cast<const Elf32_Ehdr *>(base);
    if (ehdr->e_ident[EI_CLASS] == ELFCLASS32 && ehdr->e_shoff > 0) {
        auto *shdrs = reinterpret_cast<const Elf32_Shdr *>(base + ehdr->e_shoff);
        for (int i = 0; i < ehdr->e_shnum; ++i) {
            if (shdrs[i].sh_type == SHT_DYNSYM && shdrs[i].sh_link < ehdr->e_shnum) {
                auto *syms = reinterpret_cast<const Elf32_Sym *>(base + shdrs[i].sh_offset);
                int count = shdrs[i].sh_size / sizeof(Elf32_Sym);
                const char *strtab = reinterpret_cast<const char *>(base + shdrs[shdrs[i].sh_link].sh_offset);
                for (int j = 0; j < count; ++j) {
                    if (std::strcmp(strtab + syms[j].st_name, target_sym) == 0 && syms[j].st_value != 0) {
                        result = static_cast<uintptr_t>(syms[j].st_value);
                        break;
                    }
                }
            }
            if (result != 0) break;
        }
    }
#elif defined(__aarch64__)
    auto *ehdr = reinterpret_cast<const Elf64_Ehdr *>(base);
    if (ehdr->e_ident[EI_CLASS] == ELFCLASS64 && ehdr->e_shoff > 0) {
        auto *shdrs = reinterpret_cast<const Elf64_Shdr *>(base + ehdr->e_shoff);
        for (int i = 0; i < ehdr->e_shnum; ++i) {
            if (shdrs[i].sh_type == SHT_DYNSYM && shdrs[i].sh_link < ehdr->e_shnum) {
                auto *syms = reinterpret_cast<const Elf64_Sym *>(base + shdrs[i].sh_offset);
                int count = shdrs[i].sh_size / sizeof(Elf64_Sym);
                const char *strtab = reinterpret_cast<const char *>(base + shdrs[shdrs[i].sh_link].sh_offset);
                for (int j = 0; j < count; ++j) {
                    if (std::strcmp(strtab + syms[j].st_name, target_sym) == 0 && syms[j].st_value != 0) {
                        result = static_cast<uintptr_t>(syms[j].st_value);
                        break;
                    }
                }
            }
            if (result != 0) break;
        }
    }
#endif
    munmap(map, st.st_size);
    return result;
}

static bool hook_elf_sym(uintptr_t base, const char *lib_path, const char *sym_name,
                         void *replacement, void **backup, const char *label) {
    uintptr_t off = find_elf_sym_offset(lib_path, sym_name);
    if (off == 0) {
        LOGW("Symbol not found: %s", label);
        return false;
    }
    void *addr = reinterpret_cast<void *>(base + off);
    int rc = g_hook_func(addr, replacement, backup);
    if (rc == 0 && *backup != nullptr) {
        LOGI("HOOKED %s at %p (off=0x%zx)", label, addr, (size_t)off);
        return true;
    }
    LOGW("Failed hooking %s rc=%d addr=%p", label, rc, addr);
    return false;
}

static void try_hook_audioclient(void * /*handle*/) {
    if (g_hooked.load() || !g_hook_func) return;
#if defined(__arm__)
    const char *lib_path = "/system/lib/libaudioclient.so";
    const char *sym_read = "_ZN7android11AudioRecord4readEPvjb";
    const char *sym_obt_ts = "_ZN7android11AudioRecord12obtainBufferEPNS0_6BufferEPK8timespecPS3_Pj";
    const char *sym_obt_ms = "_ZN7android11AudioRecord12obtainBufferEPNS0_6BufferEiPj";
#else
    const char *lib_path = "/system/lib64/libaudioclient.so";
    const char *sym_read = "_ZN7android11AudioRecord4readEPvmb";
    const char *sym_obt_ts = "_ZN7android11AudioRecord12obtainBufferEPNS0_6BufferEPK8timespecPS3_Pm";
    const char *sym_obt_ms = "_ZN7android11AudioRecord12obtainBufferEPNS0_6BufferEiPm";
#endif
    uintptr_t base = find_lib_base("libaudioclient.so");
    if (base == 0) {
        LOGW("libaudioclient.so not mapped yet");
        return;
    }
    int count = 0;
    uintptr_t sr_off = find_elf_sym_offset(lib_path, "_ZNK7android11AudioRecord16getHalSampleRateEv");
    const char *sr_name = "getHalSampleRate";
    if (sr_off == 0) {
        sr_off = find_elf_sym_offset(lib_path, "_ZNK7android11AudioRecord13getSampleRateEv");
        sr_name = "getSampleRate";
    }
    if (sr_off != 0) {
        fn_get_sample_rate = reinterpret_cast<GetSampleRateFn>(base + sr_off);
        LOGI("Resolved AudioRecord::%s at %p (off=0x%zx)", sr_name, (void *)fn_get_sample_rate, (size_t)sr_off);
    } else {
        LOGW("AudioRecord sample rate getter not found, using stable 16kHz fallback");
    }
    if (hook_elf_sym(base, lib_path, sym_read, (void *)hooked_read, (void **)&orig_read, "read")) count++;
    if (hook_elf_sym(base, lib_path, sym_obt_ts, (void *)hooked_obtain_ts, (void **)&orig_obtain_ts, "obtainBuffer(ts)")) count++;
    if (hook_elf_sym(base, lib_path, sym_obt_ms, (void *)hooked_obtain_ms, (void **)&orig_obtain_ms, "obtainBuffer(ms)")) count++;
    if (count > 0) {
        g_hooked.store(true);
        LOGI("Total hooked in libaudioclient.so: %d", count);
    }
}

static void on_library_loaded(const char *name, void *handle) {
    if (name && std::strstr(name, "libaudioclient.so")) {
        try_hook_audioclient(handle);
    }
}

extern "C" [[gnu::visibility("default")]] [[gnu::used]]
NativeOnModuleLoaded native_init(const NativeAPIEntries *entries) {
    if (!entries || !entries->hook_func) return nullptr;
    g_hook_func = entries->hook_func;
    LOGI("native_init called (version=%u, Hybrid MicMask SOLA + FormantEnv 20-iter + PSOLA engine)", entries->version);
    try_hook_audioclient(nullptr);
    return on_library_loaded;
}

extern "C" JNIEXPORT void JNICALL
Java_com_vcrexx_module_VCRexxHook_nativeUpdateConfig(
        JNIEnv *, jobject,
        jboolean enabled, jfloat pitch, jfloat formantSt, jfloat hpfHz,
        jfloat chestDb, jfloat presDb, jfloat airDb,
        jfloat robot, jfloat radio, jfloat echo,
        jfloat inputGain, jfloat makeupGain, jfloat gateAbsMin,
        jboolean flatten, jfloat flatHz) {
    g_enabled.store(enabled == JNI_TRUE, std::memory_order_relaxed);
    g_pitch.store(pitch, std::memory_order_relaxed);
    g_formant_st.store(formantSt, std::memory_order_relaxed);
    g_hpf_hz.store(hpfHz, std::memory_order_relaxed);
    g_chest_db.store(chestDb, std::memory_order_relaxed);
    g_pres_db.store(presDb, std::memory_order_relaxed);
    g_air_db.store(airDb, std::memory_order_relaxed);
    g_robot.store(robot, std::memory_order_relaxed);
    g_radio.store(radio, std::memory_order_relaxed);
    g_echo.store(echo, std::memory_order_relaxed);
    g_gain.store(inputGain, std::memory_order_relaxed);
    g_makeup.store(makeupGain, std::memory_order_relaxed);
    g_gate.store(gateAbsMin, std::memory_order_relaxed);
    g_flatten.store(flatten == JNI_TRUE, std::memory_order_relaxed);
    g_flat_hz.store(flatHz, std::memory_order_relaxed);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_vcrexx_module_VCRexxHook_nativeIsHooked(JNIEnv *, jobject) {
    return g_hooked.load(std::memory_order_relaxed) ? JNI_TRUE : JNI_FALSE;
}
