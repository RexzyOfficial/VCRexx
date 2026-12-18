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

static std::atomic<bool> g_enabled{false};
static std::atomic<float> g_pitch{1.0f};
static std::atomic<float> g_tone{0.0f};
static std::atomic<float> g_robot{0.0f};
static std::atomic<float> g_radio{0.0f};
static std::atomic<float> g_echo{0.0f};
static std::atomic<float> g_gain{1.0f};
static std::atomic<float> g_gate{0.005f};

static thread_local bool t_in_dsp = false;

static constexpr float PI_F = 3.14159265358979323846f;

// 2nd-order Biquad Filter (Direct Form I)
struct Biquad {
    float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f;
    float a1 = 0.0f, a2 = 0.0f;
    float x1 = 0.0f, x2 = 0.0f;
    float y1 = 0.0f, y2 = 0.0f;

    void reset() { x1 = x2 = y1 = y2 = 0.0f; }

    inline float process(float x) {
        float y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
        x2 = x1; x1 = x;
        y2 = y1; y1 = y;
        return y;
    }

    void setHighPass(float sr, float freq, float q) {
        float f = (freq < 20.0f) ? 20.0f : (freq > sr * 0.42f ? sr * 0.42f : freq);
        float w0 = 2.0f * PI_F * f / sr;
        float c = std::cos(w0), s = std::sin(w0);
        float alpha = s / (2.0f * q);
        float a0 = 1.0f + alpha;
        b0 = ((1.0f + c) * 0.5f) / a0;
        b1 = -(1.0f + c) / a0;
        b2 = ((1.0f + c) * 0.5f) / a0;
        a1 = (-2.0f * c) / a0;
        a2 = (1.0f - alpha) / a0;
    }

    void setLowPass(float sr, float freq, float q) {
        float f = (freq < 100.0f) ? 100.0f : (freq > sr * 0.45f ? sr * 0.45f : freq);
        float w0 = 2.0f * PI_F * f / sr;
        float c = std::cos(w0), s = std::sin(w0);
        float alpha = s / (2.0f * q);
        float a0 = 1.0f + alpha;
        b0 = ((1.0f - c) * 0.5f) / a0;
        b1 = (1.0f - c) / a0;
        b2 = ((1.0f - c) * 0.5f) / a0;
        a1 = (-2.0f * c) / a0;
        a2 = (1.0f - alpha) / a0;
    }

    void setPeaking(float sr, float freq, float q, float gainDb) {
        float f = (freq < 30.0f) ? 30.0f : (freq > sr * 0.42f ? sr * 0.42f : freq);
        float A = std::pow(10.0f, gainDb / 40.0f);
        float w0 = 2.0f * PI_F * f / sr;
        float c = std::cos(w0), s = std::sin(w0);
        float alpha = s / (2.0f * q);
        float a0 = 1.0f + alpha / A;
        b0 = (1.0f + alpha * A) / a0;
        b1 = (-2.0f * c) / a0;
        b2 = (1.0f - alpha * A) / a0;
        a1 = (-2.0f * c) / a0;
        a2 = (1.0f - alpha / A) / a0;
    }
};

// DSP State
static std::mutex g_dsp_mutex;
static float g_last_sr = 16000.0f;
static float g_last_tone = 999.0f;
static float g_last_pitch = 999.0f;

static Biquad g_hp_in;
static Biquad g_lp_anti;
static Biquad g_eq_chest;
static Biquad g_eq_presence;
static Biquad g_eq_air;
static Biquad g_radio_hp;
static Biquad g_radio_lp;

// Smooth cubic-interpolated dual-tap pitch shifter with generous safety margin
static constexpr int PITCH_BUF_SIZE = 16384;
static constexpr int PITCH_BUF_MASK = PITCH_BUF_SIZE - 1;
static float g_pitch_buf[PITCH_BUF_SIZE] = {0};
static int g_pitch_w = 0;
static float g_phase = 0.0f;
static float g_pitch_smooth = 1.0f;

// Echo delay line
static constexpr int ECHO_BUF_SIZE = 32768;
static constexpr int ECHO_BUF_MASK = ECHO_BUF_SIZE - 1;
static float g_echo_buf[ECHO_BUF_SIZE] = {0};
static int g_echo_w = 0;

// Ring mod / gate / DC blocker
static double g_mod_phase = 0.0;
static float g_gate_env = 0.0f;
static float g_gate_gain = 1.0f;

// Fast 4-point Hermite interpolation to eliminate zipper/raspy ("serek") artifacts
static inline float read_pitch_hermite(float delay_samples) {
    float idx_f = static_cast<float>(g_pitch_w) - delay_samples;
    while (idx_f < 0.0f) idx_f += PITCH_BUF_SIZE;
    int i1 = static_cast<int>(idx_f) & PITCH_BUF_MASK;
    float t = idx_f - std::floor(idx_f);

    float y0 = g_pitch_buf[(i1 - 1) & PITCH_BUF_MASK];
    float y1 = g_pitch_buf[i1];
    float y2 = g_pitch_buf[(i1 + 1) & PITCH_BUF_MASK];
    float y3 = g_pitch_buf[(i1 + 2) & PITCH_BUF_MASK];

    float c0 = y1;
    float c1 = 0.5f * (y2 - y0);
    float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + c0;
}

static void update_filters_if_needed(float sr, float tone, float pitch) {
    if (std::fabs(sr - g_last_sr) < 1.0f &&
        std::fabs(tone - g_last_tone) < 0.01f &&
        std::fabs(pitch - g_last_pitch) < 0.01f) {
        return;
    }
    g_last_sr = sr;
    g_last_tone = tone;
    g_last_pitch = pitch;

    // Input HPF removes rumble/breath pop; higher cut for female/anime voices
    float hp_freq = 85.0f;
    if (tone > 0.05f) hp_freq = 85.0f + tone * 115.0f; // up to ~200 Hz
    g_hp_in.setHighPass(sr, hp_freq, 0.707f);

    // Smooth anti-hiss / anti-alias LPF
    float lp_freq = (sr > 24000.0f) ? 8800.0f : 6500.0f;
    if (tone < -0.1f) lp_freq *= (1.0f + tone * 0.25f);
    g_lp_anti.setLowPass(sr, lp_freq, 0.707f);

    // Formant-style chest resonance EQ (~210 Hz): cut for female, boost for deep male
    float chest_db = (tone >= 0.0f) ? (-tone * 7.5f) : (-tone * 6.5f);
    g_eq_chest.setPeaking(sr, 210.0f, 1.1f, chest_db);

    // Vocal clarity / presence EQ (~2.3 kHz)
    float pres_db = (tone >= 0.0f) ? (tone * 4.5f) : (tone * 2.5f);
    g_eq_presence.setPeaking(sr, 2300.0f, 1.0f, pres_db);

    // Subtle air/de-harsh control (~4.4 kHz): gently tames serek/sibilance
    float air_db = (pitch > 1.2f) ? -2.2f : 0.0f;
    g_eq_air.setPeaking(sr, 4400.0f, 1.4f, air_db);

    // Radio bandpass
    g_radio_hp.setHighPass(sr, 420.0f, 0.9f);
    g_radio_lp.setLowPass(sr, 2850.0f, 0.9f);
}

static inline float soft_limit(float x) {
    // Transparent up to 0.75, smooth curve above so normal speech never distorts
    float a = std::fabs(x);
    if (a <= 0.75f) return x;
    float excess = (a - 0.75f) / 0.25f;
    float compressed = 0.75f + 0.22f * std::tanh(excess);
    return (x >= 0.0f) ? compressed : -compressed;
}

static inline float process_sample(float input, float sr,
                                   float pitch, float tone,
                                   float robot, float radio,
                                   float echo, float gain, float gate) {
    // Smooth pitch changes to avoid zipper noise
    g_pitch_smooth += 0.005f * (pitch - g_pitch_smooth);

    // 1. Clean input HPF + smooth noise gate (prevents harsh gating chop)
    float x = g_hp_in.process(input);
    float abs_in = std::fabs(x);
    g_gate_env = (abs_in > g_gate_env) ? (g_gate_env * 0.88f + abs_in * 0.12f)
                                       : (g_gate_env * 0.9985f);
    float target_g = (gate > 0.001f && g_gate_env < gate) ? 0.12f : 1.0f;
    g_gate_gain += 0.015f * (target_g - g_gate_gain);
    x *= g_gate_gain;

    // 2. Smooth Hermite 3-tap Hann pitch shifter with wide safety margin (64 samples)
    // Eliminates write-head collision crackling & reduces tremolo/hoarseness
    g_pitch_buf[g_pitch_w] = x;
    float pitched = x;
    if (std::fabs(g_pitch_smooth - 1.0f) >= 0.02f) {
        float win = sr * 0.048f; // 48ms window (~768 @ 16kHz, ~2304 @ 48kHz)
        if (win < 512.0f) win = 512.0f;
        if (win > 3072.0f) win = 3072.0f;

        float rate = (1.0f - g_pitch_smooth) / win;
        g_phase += rate;
        while (g_phase >= 1.0f) g_phase -= 1.0f;
        while (g_phase < 0.0f) g_phase += 1.0f;

        // 3 evenly spaced taps (120 degrees apart) with sin^2 Hann weights -> sum is always 1.0
        constexpr float SAFETY_MARGIN = 64.0f;
        float sum = 0.0f;
        float wsum = 0.0f;
        for (int k = 0; k < 3; ++k) {
            float ph = g_phase + k * (1.0f / 3.0f);
            if (ph >= 1.0f) ph -= 1.0f;
            float s = std::sin(PI_F * ph);
            float w = s * s; // Hann window
            float d = ph * win + SAFETY_MARGIN;
            sum += read_pitch_hermite(d) * w;
            wsum += w;
        }
        pitched = (wsum > 0.0001f) ? (sum / wsum) : x;
    }
    g_pitch_w = (g_pitch_w + 1) & PITCH_BUF_MASK;

    // 3. Formant-style EQ + anti-hiss LPF
    float eq = g_eq_chest.process(pitched);
    eq = g_eq_presence.process(eq);
    eq = g_eq_air.process(eq);
    eq = g_lp_anti.process(eq);

    // 4. Robot ring-modulator (cleaner 65 Hz dual-harmonic carrier)
    float robot_out = eq;
    if (robot > 0.01f) {
        g_mod_phase += 2.0 * 3.14159265358979323846 * 65.0 / sr;
        if (g_mod_phase > 2.0 * 3.14159265358979323846) {
            g_mod_phase -= 2.0 * 3.14159265358979323846;
        }
        float c1 = static_cast<float>(std::sin(g_mod_phase));
        float c2 = static_cast<float>(std::sin(g_mod_phase * 2.0)) * 0.35f;
        float mod = eq * (c1 + c2) * 1.15f;
        robot_out = eq * (1.0f - robot) + mod * robot;
    }

    // 5. Radio bandpass (real 2nd-order HPF + LPF)
    float radio_out = robot_out;
    if (radio > 0.01f) {
        float bp = g_radio_lp.process(g_radio_hp.process(robot_out));
        float grit = std::tanh(bp * 1.9f) * 0.85f;
        radio_out = robot_out * (1.0f - radio) + grit * radio;
    }

    // 6. Clean echo / cavern delay (~190ms)
    float echo_out = radio_out;
    if (echo > 0.01f) {
        int delay_s = static_cast<int>(sr * 0.19f);
        if (delay_s < 512) delay_s = 512;
        if (delay_s >= ECHO_BUF_SIZE) delay_s = ECHO_BUF_SIZE - 1;
        int r_idx = (g_echo_w - delay_s) & ECHO_BUF_MASK;
        float delayed = g_echo_buf[r_idx];
        g_echo_buf[g_echo_w] = radio_out + delayed * (0.35f * echo + 0.08f);
        g_echo_w = (g_echo_w + 1) & ECHO_BUF_MASK;
        echo_out = radio_out + delayed * (echo * 0.72f);
    } else {
        g_echo_buf[g_echo_w] = 0.0f;
        g_echo_w = (g_echo_w + 1) & ECHO_BUF_MASK;
    }

    // 7. Clean gain + transparent soft limiter
    return soft_limit(echo_out * gain);
}

static inline float infer_sample_rate(size_t samples) {
    if (samples >= 480 && (samples % 480 == 0)) return 48000.0f;
    if (samples > 1280) return 48000.0f;
    return 16000.0f;
}

static void process_pcm16_buffer(void *buffer, size_t byte_count) {
    if (!buffer || byte_count < 2 || byte_count > 131072) return;
    if (!g_enabled.load(std::memory_order_relaxed)) return;

    int16_t *pcm = static_cast<int16_t *>(buffer);
    size_t samples = byte_count / 2;
    float pitch = g_pitch.load(std::memory_order_relaxed);
    float tone = g_tone.load(std::memory_order_relaxed);
    float robot = g_robot.load(std::memory_order_relaxed);
    float radio = g_radio.load(std::memory_order_relaxed);
    float echo = g_echo.load(std::memory_order_relaxed);
    float gain = g_gain.load(std::memory_order_relaxed);
    float gate = g_gate.load(std::memory_order_relaxed);
    float sr = infer_sample_rate(samples);

    std::lock_guard<std::mutex> lock(g_dsp_mutex);
    update_filters_if_needed(sr, tone, pitch);
    for (size_t i = 0; i < samples; ++i) {
        float s = static_cast<float>(pcm[i]) / 32768.0f;
        float o = process_sample(s, sr, pitch, tone, robot, radio, echo, gain, gate);
        int v = static_cast<int>(o * 32767.0f);
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        pcm[i] = static_cast<int16_t>(v);
    }
}

using AudioRecordReadFn = ssize_t (*)(void *thiz, void *buffer, size_t userSize, bool blocking);
using ObtainBufferTsFn = int32_t (*)(void *thiz, AudioRecordBuffer *audioBuffer,
                                     const struct timespec *requested,
                                     struct timespec *elapsed, size_t *nonContig);
using ObtainBufferMsFn = int32_t (*)(void *thiz, AudioRecordBuffer *audioBuffer,
                                     int32_t waitCount, size_t *nonContig);

static AudioRecordReadFn orig_read = nullptr;
static ObtainBufferTsFn orig_obtain_ts = nullptr;
static ObtainBufferMsFn orig_obtain_ms = nullptr;

static ssize_t hooked_read(void *thiz, void *buffer, size_t userSize, bool blocking) {
    if (!orig_read) return -1;
    bool prev = t_in_dsp;
    t_in_dsp = true;
    ssize_t ret = orig_read(thiz, buffer, userSize, blocking);
    t_in_dsp = prev;
    if (ret >= 2 && buffer != nullptr) {
        if (!g_logged_read.exchange(true)) {
            LOGI("AudioRecord::read FIRED! bytes=%zd enabled=%d pitch=%.2f",
                 ret, g_enabled.load() ? 1 : 0, g_pitch.load());
        }
        process_pcm16_buffer(buffer, static_cast<size_t>(ret));
    }
    return ret;
}

static int32_t hooked_obtain_ts(void *thiz, AudioRecordBuffer *audioBuffer,
                                const struct timespec *requested,
                                struct timespec *elapsed, size_t *nonContig) {
    if (!orig_obtain_ts) return -1;
    int32_t status = orig_obtain_ts(thiz, audioBuffer, requested, elapsed, nonContig);
    if (!t_in_dsp && status == 0 && audioBuffer && audioBuffer->raw && audioBuffer->size >= 2) {
        if (!g_logged_obtain1.exchange(true)) {
            LOGI("AudioRecord::obtainBuffer(ts) FIRED! frames=%zu bytes=%zu enabled=%d pitch=%.2f",
                 audioBuffer->frameCount, audioBuffer->size, g_enabled.load() ? 1 : 0, g_pitch.load());
        }
        process_pcm16_buffer(audioBuffer->raw, audioBuffer->size);
    }
    return status;
}

static int32_t hooked_obtain_ms(void *thiz, AudioRecordBuffer *audioBuffer,
                                int32_t waitCount, size_t *nonContig) {
    if (!orig_obtain_ms) return -1;
    int32_t status = orig_obtain_ms(thiz, audioBuffer, waitCount, nonContig);
    if (!t_in_dsp && status == 0 && audioBuffer && audioBuffer->raw && audioBuffer->size >= 2) {
        if (!g_logged_obtain2.exchange(true)) {
            LOGI("AudioRecord::obtainBuffer(ms) FIRED! frames=%zu bytes=%zu enabled=%d pitch=%.2f",
                 audioBuffer->frameCount, audioBuffer->size, g_enabled.load() ? 1 : 0, g_pitch.load());
        }
        process_pcm16_buffer(audioBuffer->raw, audioBuffer->size);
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
    LOGI("native_init called (version=%u)", entries->version);
    try_hook_audioclient(nullptr);
    return on_library_loaded;
}

extern "C" JNIEXPORT void JNICALL
Java_com_vcrexx_module_VCRexxHook_nativeUpdateConfig(
        JNIEnv *, jobject,
        jboolean enabled, jfloat pitch, jfloat tone,
        jfloat robot, jfloat radio, jfloat echo,
        jfloat gain, jfloat gate) {
    g_enabled.store(enabled == JNI_TRUE, std::memory_order_relaxed);
    g_pitch.store(pitch, std::memory_order_relaxed);
    g_tone.store(tone, std::memory_order_relaxed);
    g_robot.store(robot, std::memory_order_relaxed);
    g_radio.store(radio, std::memory_order_relaxed);
    g_echo.store(echo, std::memory_order_relaxed);
    g_gain.store(gain, std::memory_order_relaxed);
    g_gate.store(gate, std::memory_order_relaxed);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_vcrexx_module_VCRexxHook_nativeIsHooked(JNIEnv *, jobject) {
    return g_hooked.load(std::memory_order_relaxed) ? JNI_TRUE : JNI_FALSE;
}
