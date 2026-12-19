// =============================================================================
// zygisk_global.cpp — VCRexx Global Voice Changer (Zygisk, 32-bit + 64-bit)
//   Injects into normal user apps (uid >= 10000), strictly skipping system_server
//   and critical Android processes for bootloop safety.
//   Reads live config from /dev/vcrexx/cfg (synced from VCRexx app by service.sh).
//   Reuses exact VCRexx hybrid DSP headers: vcx_dsp.h, vcx_micmask_dsp.h, vcx_formant_env.h.
// =============================================================================
#include <sys/types.h>
#include "zygisk.hpp"
#include "shadowhook.h"

#include <android/log.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <elf.h>
#include <fcntl.h>
#include <mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "vcx_dsp.h"
#include "vcx_micmask_dsp.h"
#include "vcx_formant_env.h"

#define TAG "VCRexxGlobal"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

namespace {

constexpr const char* CFG_PATH  = "/dev/vcrexx/cfg";
constexpr const char* DENY_PATH = "/dev/vcrexx/deny.txt";

// Hard anti-bootloop denylist (mirrors MicMask ZygDeny)
const char* const kDenyExact[] = {
    "android",
    "com.vcrexx.module",
    "com.android.systemui",
    "com.android.settings",
    "com.android.phone",
    "com.android.server.telecom",
    "com.android.permissioncontroller",
    "com.google.android.permissioncontroller",
    "com.android.networkstack",
    "com.android.bluetooth",
    "com.android.nfc",
    "com.android.se",
    "com.google.android.gsf",
    "com.android.vending",
    "com.android.launcher", "com.android.launcher2", "com.android.launcher3",
    "com.google.android.apps.nexuslauncher", "com.miui.home", "com.mi.android.globallauncher",
    "com.oppo.launcher", "com.coloros.launcher", "net.oneplus.launcher", "com.bbk.launcher2",
    "com.huawei.android.launcher", "com.hihonor.android.launcher", "com.sec.android.app.launcher",
    "com.transsion.hilauncher", "com.zui.launcher", "com.meizu.flyme.launcher",
};

const char* const kDenyPrefix[] = {
    "com.google.android.gms",
    "com.google.process.",
    "com.android.providers.",
    "android.process.",
};

bool is_critical_process(const char* pkg) {
    if (!pkg || pkg[0] == '\0') return true;
    for (const char* d : kDenyExact) {
        if (std::strcmp(pkg, d) == 0) return true;
    }
    for (const char* p : kDenyPrefix) {
        if (std::strncmp(pkg, p, std::strlen(p)) == 0) return true;
    }
    return false;
}

bool is_user_denied(const char* pkg) {
    int fd = open(DENY_PATH, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';

    const size_t bl = std::strlen(pkg);
    const char* p = buf;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        if (*p == '#') {
            while (*p && *p != '\n') ++p;
            continue;
        }
        const char* s = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') ++p;
        size_t len = static_cast<size_t>(p - s);
        if (len == bl && std::memcmp(s, pkg, bl) == 0) return true;
    }
    return false;
}

struct LiveCfg {
    bool enabled = false;
    float pitch = 1.0f;
    float formant_st = 0.0f;
    float hpf_hz = 75.0f;
    float chest_db = 0.0f;
    float pres_db = 0.0f;
    float air_db = 0.0f;
    float robot = 0.0f;
    float radio = 0.0f;
    float echo = 0.0f;
    float gain = 1.0f;
    float makeup = 1.0f;
    float gate = 0.00177828f;
    bool flatten = false;
    float flat_hz = 115.0f;
};

static LiveCfg g_cfg;
static std::atomic<int64_t> g_last_cfg_check_ms{0};
static time_t g_last_mtime = 0;

static int64_t now_ms() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

static void maybe_reload_cfg() {
    int64_t t = now_ms();
    int64_t prev = g_last_cfg_check_ms.load(std::memory_order_relaxed);
    if (t - prev < 150) return;
    g_last_cfg_check_ms.store(t, std::memory_order_relaxed);

    struct stat st{};
    if (stat(CFG_PATH, &st) != 0) return;
    if (st.st_mtime == g_last_mtime && g_last_mtime != 0) return;

    int fd = open(CFG_PATH, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char line[256];
    ssize_t n = read(fd, line, sizeof(line) - 1);
    close(fd);
    if (n <= 0) return;
    line[n] = '\0';

    int en = 0, fl = 0;
    LiveCfg tmp;
    int got = std::sscanf(line, "%d %f %f %f %f %f %f %f %f %f %f %f %f %d %f",
                          &en, &tmp.pitch, &tmp.formant_st, &tmp.hpf_hz,
                          &tmp.chest_db, &tmp.pres_db, &tmp.air_db,
                          &tmp.robot, &tmp.radio, &tmp.echo,
                          &tmp.gain, &tmp.makeup, &tmp.gate,
                          &fl, &tmp.flat_hz);
    if (got >= 15) {
        tmp.enabled = (en != 0);
        tmp.flatten = (fl != 0);
        g_cfg = tmp;
        g_last_mtime = st.st_mtime;
    }
}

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

static std::mutex g_dsp_mutex;
static float g_cur_sr = 0.f;
static float g_last_formant = 999.f, g_last_hpf = -1.f;
static float g_last_chest = 999.f, g_last_pres = 999.f, g_last_air = 999.f;
static float g_last_gate = -1.f, g_last_pitch = -1.f, g_last_flat_hz = -1.f;
static bool g_last_flatten = false;

static vcx::VoiceGate g_voice_gate;
static mm::SolaPitchShifter g_sola;
static mm::FormantEnvShifter g_formant;
static mm::ZeroPhaseRobot g_robot_fx;
static mm::MegaphoneFx g_megaphone_fx;
static mm::TelephoneFx g_telephone_fx;
static mm::CaveReverbFx g_cave_fx;
static mm::SoftCompressor g_comp;
static mm::EnvelopeLimiter g_limiter;
static vcx::Biquad g_hpf_in, g_lpf_anti, g_radio_hp, g_radio_lp;
static PeakingEq g_eq_chest, g_eq_pres, g_eq_air;

static constexpr int ECHO_BUF_SIZE = 32768;
static constexpr int ECHO_BUF_MASK = ECHO_BUF_SIZE - 1;
static float g_echo_buf[ECHO_BUF_SIZE] = {0};
static int g_echo_w = 0;
static double g_mod_phase = 0.0;
static float g_gain_smooth = 1.0f, g_makeup_smooth = 1.0f;
static constexpr int MAX_BLOCK = 2048;
static float g_work[MAX_BLOCK];

static thread_local bool t_in_dsp = false;

static void init_or_update_dsp(float sr, const LiveCfg& c) {
    if (std::fabs(sr - g_cur_sr) > 1.f) {
        g_cur_sr = sr;
        vcx::VoiceGate::Config gc;
        gc.absMin = c.gate;
        gc.floorGain = 0.0f;
        gc.openRatio = 3.0f;
        gc.closeRatio = 1.8f;
        gc.holdMs = 160.f;
        gc.lookaheadMs = 4.f;
        gc.learnMs = 0.f;
        gc.maxFloor = 0.015f;
        g_voice_gate.init(sr, gc);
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
        g_last_formant = 999.f; g_last_hpf = -1.f;
        g_last_chest = 999.f; g_last_pres = 999.f; g_last_air = 999.f;
        g_last_gate = c.gate; g_last_pitch = -1.f; g_last_flat_hz = -1.f;
    } else if (std::fabs(c.gate - g_last_gate) > 0.0001f) {
        g_last_gate = c.gate;
        vcx::VoiceGate::Config gc;
        gc.absMin = c.gate;
        gc.floorGain = 0.0f;
        gc.openRatio = 3.0f;
        gc.closeRatio = 1.8f;
        gc.holdMs = 160.f;
        gc.lookaheadMs = 4.f;
        gc.learnMs = 0.f;
        gc.maxFloor = 0.015f;
        g_voice_gate.init(sr, gc);
    }

    if (std::fabs(c.formant_st - g_last_formant) > 0.01f ||
        std::fabs(c.pitch - g_last_pitch) > 0.005f ||
        c.flatten != g_last_flatten ||
        std::fabs(c.flat_hz - g_last_flat_hz) > 0.5f) {
        bool fc = (c.flatten != g_last_flatten);
        g_last_formant = c.formant_st;
        g_last_pitch = c.pitch;
        g_last_flatten = c.flatten;
        g_last_flat_hz = c.flat_hz;
        g_sola.setRatio(c.pitch);
        if (c.flatten) {
            g_formant.setSemitones(0.0f);
        } else {
            float pitch_st = 12.0f * std::log2(std::max(0.25f, c.pitch));
            g_formant.setSemitones(c.formant_st - pitch_st);
        }
        if (fc) {
            if (c.flatten) {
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

    if (std::fabs(c.hpf_hz - g_last_hpf) > 0.5f) {
        g_last_hpf = c.hpf_hz;
        g_hpf_in.highpass(sr, c.hpf_hz, 0.7071f);
    }
    if (std::fabs(c.chest_db - g_last_chest) > 0.05f) {
        g_last_chest = c.chest_db;
        g_eq_chest.set(sr, 210.f, 1.1f, c.chest_db);
    }
    if (std::fabs(c.pres_db - g_last_pres) > 0.05f) {
        g_last_pres = c.pres_db;
        g_eq_pres.set(sr, 2300.f, 1.0f, c.pres_db);
    }
    if (std::fabs(c.air_db - g_last_air) > 0.05f) {
        g_last_air = c.air_db;
        g_eq_air.set(sr, 4400.f, 1.2f, c.air_db);
    }
}

static void process_pcm16_buffer(void* buffer, size_t byte_count, float real_sr) {
    if (!buffer || byte_count < 2 || byte_count > 131072) return;
    std::lock_guard<std::mutex> lock(g_dsp_mutex);
    maybe_reload_cfg();
    if (!g_cfg.enabled) return;

    vcx::ScopedFlushToZero ftz;
    const LiveCfg c = g_cfg;
    const float sr = (real_sr >= 8000.f && real_sr <= 48000.f) ? real_sr : 16000.f;
    const float robot = std::min(c.robot, 0.25f);
    init_or_update_dsp(sr, c);

    int16_t* pcm = static_cast<int16_t*>(buffer);
    size_t total = byte_count / 2;
    size_t offset = 0;

    while (offset < total) {
        int n = static_cast<int>(std::min(total - offset, static_cast<size_t>(MAX_BLOCK)));
        for (int i = 0; i < n; ++i) {
            g_gain_smooth += 0.01f * (c.gain - g_gain_smooth);
            float x = (static_cast<float>(pcm[offset + i]) / 32768.0f) * g_gain_smooth;
            x = g_hpf_in.process(x);
            g_work[i] = g_voice_gate.process(x);
        }

        if (c.flatten) {
            if (c.flat_hz >= 350.f) g_cave_fx.process(g_work, n);
            else if (c.flat_hz >= 250.f) g_telephone_fx.process(g_work, n);
            else if (c.flat_hz >= 150.f) g_megaphone_fx.process(g_work, n);
            else g_robot_fx.process(g_work, n);
        } else {
            g_sola.process(g_work, g_work, n);
            g_formant.process(g_work, n);
        }

        int echo_delay = std::max(512, std::min(ECHO_BUF_SIZE - 1, static_cast<int>(sr * 0.22f)));
        for (int i = 0; i < n; ++i) {
            float y = g_lpf_anti.process(g_eq_air.process(g_eq_pres.process(g_eq_chest.process(g_work[i]))));
            if (robot > 0.01f) {
                g_mod_phase += 2.0 * 3.14159265358979323846 * 65.0 / sr;
                if (g_mod_phase > 2.0 * 3.14159265358979323846) g_mod_phase -= 2.0 * 3.14159265358979323846;
                float mod = y * static_cast<float>(std::sin(g_mod_phase)) * 1.4f;
                y = y * (1.0f - robot) + mod * robot;
            }
            if (c.radio > 0.01f) {
                float bp = g_radio_lp.process(g_radio_hp.process(y));
                float grit = std::tanh(bp * 1.7f) * 0.9f;
                y = y * (1.0f - c.radio) + grit * c.radio;
            }
            if (c.echo > 0.01f) {
                int r_idx = (g_echo_w - echo_delay) & ECHO_BUF_MASK;
                float d = g_echo_buf[r_idx];
                g_echo_buf[g_echo_w] = y + d * (0.32f * c.echo + 0.06f);
                g_echo_w = (g_echo_w + 1) & ECHO_BUF_MASK;
                y += d * (c.echo * 0.65f);
            } else {
                g_echo_buf[g_echo_w] = 0.0f;
                g_echo_w = (g_echo_w + 1) & ECHO_BUF_MASK;
            }
            y = g_comp.process(y);
            g_makeup_smooth += 0.01f * (c.makeup - g_makeup_smooth);
            float out = g_limiter.process(y * g_makeup_smooth);
            int v = static_cast<int>(out * 32767.0f);
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            pcm[offset + i] = static_cast<int16_t>(v);
        }
        offset += n;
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
static std::atomic<bool> g_hooks_installed{false};

static inline float query_sr(const void* thiz) {
    if (fn_get_sr && thiz) {
        uint32_t sr = fn_get_sr(thiz);
        if (sr >= 8000 && sr <= 48000) return static_cast<float>(sr);
    }
    return (g_cur_sr >= 8000.f && g_cur_sr <= 48000.f) ? g_cur_sr : 16000.f;
}

static ssize_t proxy_read(void* thiz, void* buffer, size_t userSize, bool blocking) {
    SHADOWHOOK_STACK_SCOPE();
    bool prev = t_in_dsp;
    t_in_dsp = true;
    ssize_t ret = SHADOWHOOK_CALL_PREV(proxy_read, thiz, buffer, userSize, blocking);
    t_in_dsp = prev;
    if (ret >= 2 && buffer) process_pcm16_buffer(buffer, static_cast<size_t>(ret), query_sr(thiz));
    return ret;
}

static int32_t proxy_obtain_ts(void* thiz, AudioRecordBuffer* ab,
                               const struct timespec* req, struct timespec* el, size_t* nc) {
    SHADOWHOOK_STACK_SCOPE();
    int32_t st = SHADOWHOOK_CALL_PREV(proxy_obtain_ts, thiz, ab, req, el, nc);
    if (!t_in_dsp && st == 0 && ab && ab->raw && ab->size >= 2) {
        process_pcm16_buffer(ab->raw, ab->size, query_sr(thiz));
    }
    return st;
}

static int32_t proxy_obtain_ms(void* thiz, AudioRecordBuffer* ab, int32_t wc, size_t* nc) {
    SHADOWHOOK_STACK_SCOPE();
    int32_t st = SHADOWHOOK_CALL_PREV(proxy_obtain_ms, thiz, ab, wc, nc);
    if (!t_in_dsp && st == 0 && ab && ab->raw && ab->size >= 2) {
        process_pcm16_buffer(ab->raw, ab->size, query_sr(thiz));
    }
    return st;
}

static void install_hooks() {
    if (g_hooks_installed.exchange(true)) return;
    shadowhook_init(SHADOWHOOK_MODE_UNIQUE, false);

#if defined(__arm__)
    const char* sym_read   = "_ZN7android11AudioRecord4readEPvjb";
    const char* sym_obt_ts = "_ZN7android11AudioRecord12obtainBufferEPNS0_6BufferEPK8timespecPS3_Pj";
    const char* sym_obt_ms = "_ZN7android11AudioRecord12obtainBufferEPNS0_6BufferEiPj";
#else
    const char* sym_read   = "_ZN7android11AudioRecord4readEPvmb";
    const char* sym_obt_ts = "_ZN7android11AudioRecord12obtainBufferEPNS0_6BufferEPK8timespecPS3_Pm";
    const char* sym_obt_ms = "_ZN7android11AudioRecord12obtainBufferEPNS0_6BufferEiPm";
#endif

    void* h = shadowhook_dlopen("libaudioclient.so");
    if (h) {
        fn_get_sr = reinterpret_cast<GetSampleRateFn>(
            shadowhook_dlsym_dynsym(h, "_ZNK7android11AudioRecord16getHalSampleRateEv"));
        if (!fn_get_sr) {
            fn_get_sr = reinterpret_cast<GetSampleRateFn>(
                shadowhook_dlsym_dynsym(h, "_ZNK7android11AudioRecord13getSampleRateEv"));
        }
        shadowhook_dlclose(h);
    }

    int count = 0;
    if (shadowhook_hook_sym_name("libaudioclient.so", sym_read,
                                 reinterpret_cast<void*>(proxy_read),
                                 reinterpret_cast<void**>(&orig_read))) count++;
    if (shadowhook_hook_sym_name("libaudioclient.so", sym_obt_ts,
                                 reinterpret_cast<void*>(proxy_obtain_ts),
                                 reinterpret_cast<void**>(&orig_obtain_ts))) count++;
    if (shadowhook_hook_sym_name("libaudioclient.so", sym_obt_ms,
                                 reinterpret_cast<void*>(proxy_obtain_ms),
                                 reinterpret_cast<void**>(&orig_obtain_ms))) count++;
    LOGI("Global hooks installed in libaudioclient.so: %d", count);
}

class VCRexxZygiskModule : public zygisk::ModuleBase {
 public:
    void onLoad(zygisk::Api* api, JNIEnv* env) override {
        api_ = api;
        env_ = env;
    }

    void preServerSpecialize(zygisk::ServerSpecializeArgs*) override {
        // NEVER touch system_server
        api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }

    void preAppSpecialize(zygisk::AppSpecializeArgs* args) override {
        if (!args || !args->nice_name) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        // Only hook normal user apps (uid >= 10000)
        int uid = args->uid % 100000;
        if (uid < 10000) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        const char* raw_name = env_->GetStringUTFChars(args->nice_name, nullptr);
        if (!raw_name) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        char base_pkg[256];
        std::strncpy(base_pkg, raw_name, sizeof(base_pkg) - 1);
        base_pkg[sizeof(base_pkg) - 1] = '\0';
        env_->ReleaseStringUTFChars(args->nice_name, raw_name);

        // Strip :subprocess suffix if present
        char* colon = std::strchr(base_pkg, ':');
        if (colon) *colon = '\0';

        if (is_critical_process(base_pkg) || is_user_denied(base_pkg)) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        if (access(CFG_PATH, R_OK) != 0) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        should_hook_ = true;
    }

    void postAppSpecialize(const zygisk::AppSpecializeArgs*) override {
        if (!should_hook_) return;
        install_hooks();
    }

 private:
    zygisk::Api* api_ = nullptr;
    JNIEnv* env_ = nullptr;
    bool should_hook_ = false;
};

}  // namespace

REGISTER_ZYGISK_MODULE(VCRexxZygiskModule)
