// =============================================================================
// zygisk_global.cpp — VCRexx Global Voice Changer v2 (Safe Zygisk, 32+64-bit)
//   Bootloop-safe design for Samsung One UI 6.1 / Android 14:
//   - ZERO custom sepolicy.rule, ZERO /dev/vcrexx, ZERO chcon.
//   - Zygisk Companion reads /data/adb/vcrexx/{enabled,allow.txt,deny.txt,cfg}
//     and shares live config via a read-only memfd (seqlock) over SCM_RIGHTS.
//   - Strict UID filter: ONLY 10000 <= (uid % 100000) <= 19999
//     (automatically skips system, root, audioserver, isolated/WebView 90000+).
//   - Strict prefix skip: com.samsung.*, com.sec.*, com.android.*, GMS, etc.
//   - Safe kill-switch: hooks 0 apps unless /data/adb/vcrexx/enabled exists.
//   - ZERO static C++ constructors/destructors; DSP heap-allocated lazily on
//     first AudioRecord callback.
// =============================================================================
#include <sys/types.h>
#include "zygisk.hpp"
#include "shadowhook.h"

#include <android/log.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "vcx_dsp.h"
#include "vcx_micmask_dsp.h"
#include "vcx_formant_env.h"

#define TAG "VCRexxGlobal"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

namespace {

constexpr const char* kEnabledPath = "/data/adb/vcrexx/enabled";
constexpr const char* kCfgPath     = "/data/adb/vcrexx/cfg";
constexpr const char* kDenyPath    = "/data/adb/vcrexx/deny.txt";
constexpr const char* kAllowPath   = "/data/adb/vcrexx/allow.txt";

// Hard anti-bootloop denylist (checked in app process BEFORE companion IPC)
const char* const kDenyExact[] = {
    "android",
    "com.vcrexx.module",
    "com.google.android.gsf",
    "com.google.android.apps.nexuslauncher",
    "com.miui.home",
    "com.mi.android.globallauncher",
    "com.oppo.launcher",
    "com.coloros.launcher",
    "net.oneplus.launcher",
    "com.bbk.launcher2",
    "com.huawei.android.launcher",
    "com.hihonor.android.launcher",
    "com.transsion.hilauncher",
    "com.zui.launcher",
    "com.meizu.flyme.launcher",
};

const char* const kDenyPrefix[] = {
    "com.samsung.",
    "com.sec.",
    "com.android.",
    "com.google.android.gms",
    "com.google.android.inputmethod",
    "com.google.android.webview",
    "com.google.process.",
    "android.process.",
};

static bool is_critical_process(const char* pkg) {
    if (!pkg || pkg[0] == '\0') return true;
    for (const char* d : kDenyExact) {
        if (std::strcmp(pkg, d) == 0) return true;
    }
    for (const char* p : kDenyPrefix) {
        if (std::strncmp(pkg, p, std::strlen(p)) == 0) return true;
    }
    return false;
}

// POD config shared between Companion and App via memfd seqlock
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
    uint32_t pad;
    LiveCfg cfg;
};

struct CompanionReply {
    uint8_t allow;
    uint8_t has_fd;
    uint16_t pad;
    LiveCfg cfg;
};

static LiveCfg default_cfg() {
    LiveCfg c{};
    c.enabled = 0;
    c.pitch = 1.0f;
    c.formant_st = 0.0f;
    c.hpf_hz = 75.0f;
    c.chest_db = 0.0f;
    c.pres_db = 0.0f;
    c.air_db = 0.0f;
    c.robot = 0.0f;
    c.radio = 0.0f;
    c.echo = 0.0f;
    c.gain = 1.0f;
    c.makeup = 1.0f;
    c.gate = 0.00177828f;
    c.flatten = 0;
    c.flat_hz = 115.0f;
    return c;
}

// Simple POSIX IO helpers (reliable for short IPC messages)
static bool write_all(int fd, const void* buf, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(buf);
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w <= 0) return false;
        p += w;
        n -= static_cast<size_t>(w);
    }
    return true;
}

static bool read_all(int fd, void* buf, size_t n) {
    uint8_t* p = static_cast<uint8_t*>(buf);
    while (n > 0) {
        ssize_t r = read(fd, p, n);
        if (r <= 0) return false;
        p += r;
        n -= static_cast<size_t>(r);
    }
    return true;
}

static bool send_reply_with_fd(int sock, const CompanionReply& rep, int fd_to_send) {
    struct iovec iov{};
    iov.iov_base = const_cast<CompanionReply*>(&rep);
    iov.iov_len = sizeof(rep);

    struct msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;

    char cmsg_buf[CMSG_SPACE(sizeof(int))];
    std::memset(cmsg_buf, 0, sizeof(cmsg_buf));
    if (fd_to_send >= 0 && rep.has_fd) {
        msg.msg_control = cmsg_buf;
        msg.msg_controllen = sizeof(cmsg_buf);
        struct cmsghdr* cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(cm), &fd_to_send, sizeof(int));
    }
    ssize_t s = sendmsg(sock, &msg, MSG_NOSIGNAL);
    return s == static_cast<ssize_t>(sizeof(rep));
}

static bool recv_reply_with_fd(int sock, CompanionReply* out_rep, int* out_fd) {
    *out_fd = -1;
    struct iovec iov{};
    iov.iov_base = out_rep;
    iov.iov_len = sizeof(*out_rep);

    char cmsg_buf[CMSG_SPACE(sizeof(int))];
    std::memset(cmsg_buf, 0, sizeof(cmsg_buf));

    struct msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf;
    msg.msg_controllen = sizeof(cmsg_buf);

    ssize_t r = recvmsg(sock, &msg, 0);
    if (r != static_cast<ssize_t>(sizeof(*out_rep))) return false;

    struct cmsghdr* cm = CMSG_FIRSTHDR(&msg);
    if (cm && cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS &&
        cm->cmsg_len >= CMSG_LEN(sizeof(int))) {
        int fd = -1;
        std::memcpy(&fd, CMSG_DATA(cm), sizeof(int));
        *out_fd = fd;
    }
    return true;
}

// =============================================================================
// Companion side (runs in root companion daemon; NO static C++ ctors/dtors)
// =============================================================================
static pthread_mutex_t g_comp_mutex = PTHREAD_MUTEX_INITIALIZER;
static int g_comp_memfd = -1;
static SharedCfg* g_comp_shm = nullptr;
static bool g_comp_watcher_started = false;
static time_t g_comp_last_mtime = 0;

static bool read_list_file(const char* path, const char* pkg, bool* out_nonempty) {
    if (out_nonempty) *out_nonempty = false;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[8192];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';

    const size_t bl = std::strlen(pkg);
    const char* p = buf;
    bool found = false;
    bool has_entry = false;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        if (*p == '\0') break;
        if (*p == '#') {
            while (*p && *p != '\n') ++p;
            continue;
        }
        has_entry = true;
        const char* s = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') ++p;
        size_t len = static_cast<size_t>(p - s);
        if (len == bl && std::memcmp(s, pkg, bl) == 0) found = true;
    }
    if (out_nonempty) *out_nonempty = has_entry;
    return found;
}

static bool parse_cfg_file(LiveCfg* out) {
    struct stat st{};
    if (stat(kCfgPath, &st) != 0) return false;
    if (st.st_mtime == g_comp_last_mtime && g_comp_last_mtime != 0) return false;

    int fd = open(kCfgPath, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char line[256];
    ssize_t n = read(fd, line, sizeof(line) - 1);
    close(fd);
    if (n <= 0) return false;
    line[n] = '\0';

    int en = 0, fl = 0;
    LiveCfg tmp = default_cfg();
    int got = std::sscanf(line, "%d %f %f %f %f %f %f %f %f %f %f %f %f %d %f",
                          &en, &tmp.pitch, &tmp.formant_st, &tmp.hpf_hz,
                          &tmp.chest_db, &tmp.pres_db, &tmp.air_db,
                          &tmp.robot, &tmp.radio, &tmp.echo,
                          &tmp.gain, &tmp.makeup, &tmp.gate,
                          &fl, &tmp.flat_hz);
    if (got >= 15) {
        tmp.enabled = (en != 0) ? 1 : 0;
        tmp.flatten = (fl != 0) ? 1 : 0;
        *out = tmp;
        g_comp_last_mtime = st.st_mtime;
        return true;
    }
    return false;
}

static void comp_update_shm(bool force) {
    if (!g_comp_shm) return;
    LiveCfg tmp = g_comp_shm->cfg;
    if (force) g_comp_last_mtime = 0;
    if (!parse_cfg_file(&tmp) && !force) return;

    uint32_t s = __atomic_load_n(&g_comp_shm->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&g_comp_shm->seq, s + 1, __ATOMIC_RELEASE);
    g_comp_shm->cfg = tmp;
    __atomic_store_n(&g_comp_shm->seq, s + 2, __ATOMIC_RELEASE);
}

static void* comp_watcher_thread(void*) {
    while (true) {
        sleep(1);
        pthread_mutex_lock(&g_comp_mutex);
        comp_update_shm(false);
        pthread_mutex_unlock(&g_comp_mutex);
    }
    return nullptr;
}

static void comp_ensure_init() {
    if (g_comp_memfd < 0) {
#ifdef SYS_memfd_create
        int fd = static_cast<int>(syscall(SYS_memfd_create, "vcx_cfg", MFD_CLOEXEC));
        if (fd >= 0) {
            if (ftruncate(fd, static_cast<off_t>(sizeof(SharedCfg))) == 0) {
                void* p = mmap(nullptr, sizeof(SharedCfg), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if (p != MAP_FAILED) {
                    g_comp_memfd = fd;
                    g_comp_shm = static_cast<SharedCfg*>(p);
                    g_comp_shm->seq = 0;
                    g_comp_shm->cfg = default_cfg();
                    comp_update_shm(true);
                } else {
                    close(fd);
                }
            } else {
                close(fd);
            }
        }
#endif
    }
    if (g_comp_shm && !g_comp_watcher_started) {
        g_comp_watcher_started = true;
        pthread_t th;
        if (pthread_create(&th, nullptr, comp_watcher_thread, nullptr) == 0) {
            pthread_detach(th);
        }
    }
}

static void companion_handler(int sock) {
    uint32_t len = 0;
    if (!read_all(sock, &len, sizeof(len)) || len == 0 || len >= 256) {
        close(sock);
        return;
    }
    char pkg[256];
    if (!read_all(sock, pkg, len)) {
        close(sock);
        return;
    }
    pkg[len] = '\0';

    CompanionReply rep{};
    rep.allow = 0;
    rep.has_fd = 0;
    rep.cfg = default_cfg();

    int fd_to_send = -1;
    // Kill-switch: module does NOTHING unless /data/adb/vcrexx/enabled exists
    if (access(kEnabledPath, F_OK) == 0) {
        bool denied = read_list_file(kDenyPath, pkg, nullptr);
        bool allow_nonempty = false;
        bool in_allow = read_list_file(kAllowPath, pkg, &allow_nonempty);
        if (!denied && (!allow_nonempty || in_allow)) {
            pthread_mutex_lock(&g_comp_mutex);
            comp_ensure_init();
            comp_update_shm(false);
            rep.allow = 1;
            if (g_comp_shm) {
                rep.cfg = g_comp_shm->cfg;
                if (g_comp_memfd >= 0) {
                    rep.has_fd = 1;
                    fd_to_send = g_comp_memfd;
                }
            } else {
                LiveCfg tmp = default_cfg();
                parse_cfg_file(&tmp);
                rep.cfg = tmp;
            }
            pthread_mutex_unlock(&g_comp_mutex);
        }
    }

    LOGI("companion pkg=%s allow=%u has_fd=%u en=%d pitch=%.2f",
         pkg, rep.allow, rep.has_fd, rep.cfg.enabled, rep.cfg.pitch);
    if (!send_reply_with_fd(sock, rep, fd_to_send)) {
        LOGW("sendmsg failed for %s, fallback plain write", pkg);
        rep.has_fd = 0;
        write_all(sock, &rep, sizeof(rep));
    }
    close(sock);
}

// =============================================================================
// App side (ZERO static C++ ctors/dtors; lazy heap allocation for DSP)
// =============================================================================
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

    DspEngine() {
        std::memset(echo_buf, 0, sizeof(echo_buf));
    }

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

// Strictly trivial globals (NO static C++ constructors/destructors)
static pthread_mutex_t g_dsp_mutex = PTHREAD_MUTEX_INITIALIZER;
static DspEngine* g_engine = nullptr;
static const SharedCfg* g_shared_cfg = nullptr;
static LiveCfg g_cached_cfg{};
static int64_t g_last_cfg_check_ms = 0;
static float g_last_sr = 16000.f;
static int g_hooks_installed = 0;
static thread_local bool t_in_dsp = false;

static int64_t now_ms() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

static void maybe_refresh_cfg() {
    if (!g_shared_cfg) return;
    int64_t t = now_ms();
    if (t - g_last_cfg_check_ms < 150) return;
    g_last_cfg_check_ms = t;

    for (int tries = 0; tries < 4; ++tries) {
        uint32_t s1 = __atomic_load_n(&g_shared_cfg->seq, __ATOMIC_ACQUIRE);
        if (s1 & 1U) continue;
        LiveCfg tmp = g_shared_cfg->cfg;
        uint32_t s2 = __atomic_load_n(&g_shared_cfg->seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) {
            g_cached_cfg = tmp;
            return;
        }
    }
}

static inline int64_t now_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

static int g_dbg_calls[4] = {0, 0, 0, 0};   // 0=read 1=obtain_ts 2=obtain_ms
static int g_dbg_skips = 0;

static void process_pcm16_buffer(void* buffer, size_t byte_count, float real_sr, int tag) {
    if (!buffer || byte_count < 2 || byte_count > 131072) return;
    // Never block the audio/UI path: if another thread is in the DSP, skip this buffer.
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
    // audio time of this buffer in us (16-bit mono assumed) for comparison with dt_us
    const int64_t audio_us = static_cast<int64_t>(byte_count / 2) * 1000000LL / static_cast<int64_t>(sr);
    if (n <= 3 || n % 200 == 0 || dt_us > audio_us) {
        LOGI("dsp tag=%d n=%d bytes=%zu sr=%.0f dt_us=%lld audio_us=%lld%s",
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

static void install_hooks() {
    if (__atomic_exchange_n(&g_hooks_installed, 1, __ATOMIC_ACQ_REL) != 0) return;
    int sh_rc = shadowhook_init(SHADOWHOOK_MODE_UNIQUE, false);
    if (sh_rc != 0) {
        LOGW("shadowhook_init failed rc=%d err=%d msg=%s", sh_rc, shadowhook_get_init_errno(),
             shadowhook_to_errmsg(shadowhook_get_init_errno()));
        return;
    }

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

    LOGI("shadowhook init ok, fn_get_sr=%p", reinterpret_cast<void*>(fn_get_sr));
    int count = 0;
    void* st;
    st = shadowhook_hook_sym_name("libaudioclient.so", sym_read,
                                  reinterpret_cast<void*>(proxy_read),
                                  reinterpret_cast<void**>(&orig_read));
    if (st) count++; else LOGW("hook read failed: %s", shadowhook_to_errmsg(shadowhook_get_errno()));
    st = shadowhook_hook_sym_name("libaudioclient.so", sym_obt_ts,
                                  reinterpret_cast<void*>(proxy_obtain_ts),
                                  reinterpret_cast<void**>(&orig_obtain_ts));
    if (st) count++; else LOGW("hook obtainBuffer(ts) failed: %s", shadowhook_to_errmsg(shadowhook_get_errno()));
    st = shadowhook_hook_sym_name("libaudioclient.so", sym_obt_ms,
                                  reinterpret_cast<void*>(proxy_obtain_ms),
                                  reinterpret_cast<void**>(&orig_obtain_ms));
    if (st) count++; else LOGW("hook obtainBuffer(ms) failed: %s", shadowhook_to_errmsg(shadowhook_get_errno()));
    LOGI("v2 safe hooks installed: %d", count);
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
        if (!args || !args->nice_name || !args->app_data_dir) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        // Strictly normal user apps ONLY (skips system, audioserver, isolated/WebView 90000+)
        int app_id = args->uid % 100000;
        if (app_id < 10000 || app_id > 19999) {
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

        char* colon = std::strchr(base_pkg, ':');
        if (colon) *colon = '\0';

        if (is_critical_process(base_pkg)) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        // Ask root companion (zero sepolicy.rule needed!)
        const bool is_trace = (std::strcmp(base_pkg, "com.whatsapp.w4b") == 0);
        if (is_trace) LOGI("preAppSpecialize trace pkg=%s uid=%d app_id=%d", base_pkg, args->uid, app_id);
        int sock = api_->connectCompanion();
        if (sock < 0) {
            if (is_trace) LOGW("connectCompanion failed for %s sock=%d", base_pkg, sock);
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        uint32_t len = static_cast<uint32_t>(std::strlen(base_pkg));
        CompanionReply rep{};
        int shm_fd = -1;
        bool ok = write_all(sock, &len, sizeof(len)) &&
                  write_all(sock, base_pkg, len) &&
                  recv_reply_with_fd(sock, &rep, &shm_fd);
        close(sock);

        if (is_trace) {
            LOGI("companion reply pkg=%s ok=%d allow=%u has_fd=%u shm_fd=%d en=%d",
                 base_pkg, ok ? 1 : 0, rep.allow, rep.has_fd, shm_fd, rep.cfg.enabled);
        }
        if (!ok || rep.allow == 0) {
            if (shm_fd >= 0) close(shm_fd);
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        g_cached_cfg = rep.cfg;
        if (shm_fd >= 0) {
            void* p = mmap(nullptr, sizeof(SharedCfg), PROT_READ, MAP_SHARED, shm_fd, 0);
            if (p != MAP_FAILED) {
                g_shared_cfg = static_cast<const SharedCfg*>(p);
            }
            close(shm_fd);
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
REGISTER_ZYGISK_COMPANION(companion_handler)
