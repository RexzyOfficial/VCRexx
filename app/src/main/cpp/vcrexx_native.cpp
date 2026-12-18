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
static std::atomic<float> g_gate{0.0f};

static thread_local bool t_in_dsp = false;

static std::mutex g_dsp_mutex;
static constexpr int PITCH_BUF_SIZE = 8192;
static constexpr int PITCH_BUF_MASK = PITCH_BUF_SIZE - 1;
static float g_pitch_buf[PITCH_BUF_SIZE] = {0};
static int g_pitch_w = 0;
static float g_phase = 0.0f;

static constexpr int ECHO_BUF_SIZE = 16384;
static constexpr int ECHO_BUF_MASK = ECHO_BUF_SIZE - 1;
static float g_echo_buf[ECHO_BUF_SIZE] = {0};
static int g_echo_w = 0;

static double g_mod_phase = 0.0;
static float g_tone_lp = 0.0f;
static float g_radio_hp = 0.0f;
static float g_radio_prev = 0.0f;
static float g_radio_lp = 0.0f;
static float g_gate_env = 0.0f;

static constexpr float PI_F = 3.14159265358979323846f;

static inline float read_pitch_linear(float delay_samples) {
    float idx_f = static_cast<float>(g_pitch_w) - delay_samples;
    while (idx_f < 0.0f) idx_f += PITCH_BUF_SIZE;
    int idx0 = static_cast<int>(idx_f) & PITCH_BUF_MASK;
    int idx1 = (idx0 + 1) & PITCH_BUF_MASK;
    float frac = idx_f - static_cast<int>(idx_f);
    return g_pitch_buf[idx0] * (1.0f - frac) + g_pitch_buf[idx1] * frac;
}

static inline float process_sample(float input, float sr,
                                   float pitch, float tone,
                                   float robot, float radio,
                                   float echo, float gain, float gate) {
    float abs_in = std::fabs(input);
    g_gate_env = (abs_in > g_gate_env) ? (g_gate_env * 0.85f + abs_in * 0.15f)
                                       : (g_gate_env * 0.9992f);
    float gated = (gate > 0.001f && g_gate_env < gate) ? (input * 0.08f) : input;

    g_pitch_buf[g_pitch_w] = gated;
    float pitched = gated;
    if (std::fabs(pitch - 1.0f) >= 0.02f) {
        float win = sr * 0.032f;
        if (win < 256.0f) win = 256.0f;
        if (win > 2048.0f) win = 2048.0f;
        float rate = (1.0f - pitch) / win;
        g_phase += rate;
        if (g_phase >= 1.0f) g_phase -= 1.0f;
        if (g_phase < 0.0f) g_phase += 1.0f;

        float phase2 = (g_phase >= 0.5f) ? (g_phase - 0.5f) : (g_phase + 0.5f);
        float w1 = 0.5f * (1.0f - std::cos(2.0f * PI_F * g_phase));
        float w2 = 1.0f - w1;
        pitched = read_pitch_linear(g_phase * win + 4.0f) * w1 +
                  read_pitch_linear(phase2 * win + 4.0f) * w2;
    }
    g_pitch_w = (g_pitch_w + 1) & PITCH_BUF_MASK;

    g_tone_lp += 0.18f * (pitched - g_tone_lp);
    float high = pitched - g_tone_lp;
    float toned = (tone >= 0.0f) ? (pitched + high * tone * 1.15f)
                                 : (pitched + (g_tone_lp - pitched) * (-tone) * 0.65f);

    float robot_out = toned;
    if (robot > 0.01f) {
        g_mod_phase += 2.0 * 3.14159265358979323846 * 55.0 / sr;
        if (g_mod_phase > 2.0 * 3.14159265358979323846) {
            g_mod_phase -= 2.0 * 3.14159265358979323846;
        }
        float carrier = static_cast<float>(std::sin(g_mod_phase));
        robot_out = toned * (1.0f - robot) + (toned * carrier * 1.45f) * robot;
    }

    float radio_out = robot_out;
    if (radio > 0.01f) {
        float hp = 0.88f * (g_radio_hp + robot_out - g_radio_prev);
        g_radio_prev = robot_out;
        g_radio_hp = hp;
        g_radio_lp += 0.42f * (hp - g_radio_lp);
        float grit = std::tanh(g_radio_lp * 1.8f);
        radio_out = robot_out * (1.0f - radio) + grit * radio;
    }

    float echo_out = radio_out;
    if (echo > 0.01f) {
        int delay_s = static_cast<int>(sr * 0.185f);
        if (delay_s < 512) delay_s = 512;
        if (delay_s >= ECHO_BUF_SIZE) delay_s = ECHO_BUF_SIZE - 1;
        int r_idx = (g_echo_w - delay_s) & ECHO_BUF_MASK;
        float delayed = g_echo_buf[r_idx];
        g_echo_buf[g_echo_w] = radio_out + delayed * (0.38f * echo + 0.12f);
        g_echo_w = (g_echo_w + 1) & ECHO_BUF_MASK;
        echo_out = radio_out + delayed * echo;
    } else {
        g_echo_buf[g_echo_w] = 0.0f;
        g_echo_w = (g_echo_w + 1) & ECHO_BUF_MASK;
    }

    float out = std::tanh(echo_out * gain);
    if (out > 0.98f) out = 0.98f;
    if (out < -0.98f) out = -0.98f;
    return out;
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
    float sr = (samples > 1024) ? 48000.0f : 16000.0f;

    std::lock_guard<std::mutex> lock(g_dsp_mutex);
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
