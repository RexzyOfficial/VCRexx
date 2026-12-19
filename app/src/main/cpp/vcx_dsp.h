// =============================================================================
// vcx_dsp.h  -  Upgrade DSP untuk vcrexx_native.cpp
//   C++17, header-only, ZERO heap allocation (semua buffer = member array),
//   aman dipanggil dari callback audio (hook AudioRecord::read).
//
//   Isi:
//     1. ScopedFlushToZero  : matikan denormal di thread audio (ARMv7/AArch64)
//     2. Biquad             : RBJ LPF/HPF
//     3. VoiceGate          : noise gate hysteresis + hold + look-ahead + noise-floor tracker
//     4. PsolaShifter       : pitch-synchronous shifter, PITCH dan FORMANT dipisah,
//                             + mode "flatten" (monoton) buat Robot
//     5. Preset + contoh rantai di bagian paling bawah
//
//   Build (NDK):  -std=c++17 -O3 -ffast-math -mfpu=neon  (armeabi-v7a)
// =============================================================================
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace vcx {

constexpr float kPi = 3.14159265358979323846f;

// -----------------------------------------------------------------------------
// 1. Flush-to-zero (denormal = penyebab CPU spike di IIR/echo feedback ARM)
//    Pakai di awal hook read(), otomatis restore di akhir scope.
// -----------------------------------------------------------------------------
class ScopedFlushToZero {
 public:
  ScopedFlushToZero() {
#if defined(__aarch64__)
    uint64_t v;
    asm volatile("mrs %0, fpcr" : "=r"(v));
    saved_ = v;
    v |= (1ull << 24);
    asm volatile("msr fpcr, %0" ::"r"(v));
#elif defined(__arm__)
    uint32_t v;
    asm volatile("vmrs %0, fpscr" : "=r"(v));
    saved_ = v;
    v |= (1u << 24);
    asm volatile("vmsr fpscr, %0" ::"r"(v));
#endif
  }
  ~ScopedFlushToZero() {
#if defined(__aarch64__)
    asm volatile("msr fpcr, %0" ::"r"(saved_));
#elif defined(__arm__)
    asm volatile("vmsr fpscr, %0" ::"r"((uint32_t)saved_));
#endif
  }
  ScopedFlushToZero(const ScopedFlushToZero&) = delete;
  ScopedFlushToZero& operator=(const ScopedFlushToZero&) = delete;

 private:
  uint64_t saved_ = 0;
};

// -----------------------------------------------------------------------------
// 2. Biquad (RBJ, transposed DF-II)
// -----------------------------------------------------------------------------
struct Biquad {
  float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
  void reset() { z1 = z2 = 0.f; }
  void lowpass(float fs, float fc, float q = 0.70710678f) { design(fs, fc, q, false); }
  void highpass(float fs, float fc, float q = 0.70710678f) { design(fs, fc, q, true); }
  inline float process(float x) {
    const float y = b0 * x + z1;
    z1 = b1 * x - a1 * y + z2;
    z2 = b2 * x - a2 * y;
    return y;
  }

 private:
  void design(float fs, float fc, float q, bool hp) {
    fc = std::min(fc, 0.47f * fs);
    const float w0 = 2.f * kPi * fc / fs, c = cosf(w0), al = sinf(w0) / (2.f * q);
    const float a0 = 1.f + al;
    if (hp) { b0 = (1.f + c) * 0.5f; b1 = -(1.f + c); b2 = b0; }
    else    { b0 = (1.f - c) * 0.5f; b1 = 1.f - c;    b2 = b0; }
    a1 = -2.f * c; a2 = 1.f - al;
    b0 /= a0; b1 /= a0; b2 /= a0; a1 /= a0; a2 /= a0;
  }
};

// -----------------------------------------------------------------------------
// 3. VoiceGate
//    - detektor: high-passed (~250 Hz) |x| -> envelope
//    - noise floor otomatis (turun cepat, naik pelan, beku saat gate terbuka)
//    - histeresis: buka di floor*openRatio, tutup di floor*closeRatio
//    - hold 140 ms biar ujung kata / jeda napas nggak kepotong
//    - look-ahead 4 ms biar awal kata (konsonan P/T/K) nggak ke-clip
//    - floorGain = 0 -> senyap total (bukan 0.12 yang bocor ~ -18 dB)
// -----------------------------------------------------------------------------
class VoiceGate {
 public:
  struct Config {
    float openRatio = 3.0f;    // ~ +9.5 dB di atas noise floor
    float closeRatio = 1.8f;   // ~ +5 dB
    float absMin = 0.0020f;    // ~ -54 dBFS, lantai absolut (input SESUDAH mic gain)
    float holdMs = 140.f;
    float attackMs = 2.f;
    float releaseMs = 70.f;
    float floorGain = 0.0f;    // 0 = mute total
    float lookaheadMs = 4.f;
    float learnMs = 0.f;       // 0 = langsung siap dari kata pertama
    float maxFloor = 0.015f;   // batas atas noise floor biar suara nggak pernah ditelan
  };

  void init(float fs) { init(fs, Config{}); }
  void init(float fs, const Config& c) {
    fs_ = fs; cfg_ = c;
    lookLen_ = std::max(1, std::min(kMaxLook, (int)(c.lookaheadMs * 0.001f * fs)));
    std::memset(look_, 0, sizeof(look_));
    lookPos_ = 0;
    aDet_ = 1.f - expf(-2.f * kPi * 250.f / fs);
    aEnvAtk_ = tc(1.f); aEnvRel_ = tc(25.f);
    aFloorDn_ = tc(250.f); aFloorUpClosed_ = tc(2500.f); aFloorUpOpen_ = tc(30000.f);
    aLearn_ = tc(100.f);
    aGainAtk_ = tc(c.attackMs); aGainRel_ = tc(c.releaseMs);
    holdSamples_ = (int)(c.holdMs * 0.001f * fs);
    learnLeft_ = (int)(c.learnMs * 0.001f * fs);
    dlp_ = env_ = 0.f; nf_ = 0.001f; gain_ = c.floorGain; open_ = false; hold_ = 0;
  }

  inline float process(float x) {
    // --- detektor
    dlp_ += aDet_ * (x - dlp_);
    const float a = fabsf(x - dlp_);
    env_ += (a > env_ ? aEnvAtk_ : aEnvRel_) * (a - env_);

    if (learnLeft_ > 0) {                       // fase belajar noise floor
      --learnLeft_;
      nf_ += aLearn_ * (env_ - nf_);
      if (nf_ > cfg_.maxFloor) nf_ = cfg_.maxFloor;
    } else {
      if (env_ < nf_) nf_ += aFloorDn_ * (env_ - nf_);
      else nf_ += (open_ ? aFloorUpOpen_ : aFloorUpClosed_) * (env_ - nf_);
      if (nf_ > cfg_.maxFloor) nf_ = cfg_.maxFloor;
      const float openThr = nf_ * cfg_.openRatio + cfg_.absMin;
      const float closeThr = nf_ * cfg_.closeRatio + cfg_.absMin;
      if (!open_) {
        if (env_ > openThr) { open_ = true; hold_ = holdSamples_; }
      } else if (env_ > closeThr) {
        hold_ = holdSamples_;
      } else if (--hold_ <= 0) {
        open_ = false;
      }
    }
    const float target = open_ ? 1.f : cfg_.floorGain;
    gain_ += (target > gain_ ? aGainAtk_ : aGainRel_) * (target - gain_);

    // --- look-ahead: keputusan dari sinyal "sekarang", dipakai ke sinyal tertunda
    const float d = look_[lookPos_];
    look_[lookPos_] = x;
    if (++lookPos_ >= lookLen_) lookPos_ = 0;
    return d * gain_;
  }
  bool isOpen() const { return open_; }
  int latencySamples() const { return lookLen_; }

 private:
  static constexpr int kMaxLook = 256;  // cukup untuk 4 ms @ 48 kHz (192)
  float tc(float ms) const { return 1.f - expf(-1.f / (0.001f * ms * fs_)); }
  float fs_ = 16000.f; Config cfg_;
  float look_[kMaxLook]; int lookLen_ = 1, lookPos_ = 0;
  float aDet_ = 0, aEnvAtk_ = 0, aEnvRel_ = 0, aFloorDn_ = 0, aFloorUpClosed_ = 0,
        aFloorUpOpen_ = 0, aLearn_ = 0, aGainAtk_ = 0, aGainRel_ = 0;
  float dlp_ = 0, env_ = 0, nf_ = 0.01f, gain_ = 0;
  int holdSamples_ = 0, hold_ = 0, learnLeft_ = 0;
  bool open_ = false;
};

// -----------------------------------------------------------------------------
// 4. PsolaShifter  (pitch-synchronous, formant terpisah dari pitch)
//
//  Kenapa bukan delay-line Hann 3-tap lagi:
//   * crossfade tanpa sinkron fase -> amplitudo "berdenyut" di rate grain
//     (window 48 ms ~ 20 Hz) = suara BERGETAR / serek.
//   * resampling murni menggeser pitch DAN formant bersamaan -> 1.4x udah chipmunk.
//
//  Cara kerja:
//   - tracker pitch (NSDF/McLeod) di sinyal ter-decimate ~4 kHz, tiap 5 ms
//   - pitch mark dilacak pakai waveform-similarity (NCC) di sinyal LPF 900 Hz,
//     resolusi sub-sample (parabolic)
//   - tiap grain (Hann, lebar 2*T0/formant) dibaca dengan langkah = formant ratio
//     (ini yang menggeser formant), lalu diletakkan tiap S = T0/pitch (ini pitch)
//   - unvoiced (s, f, napas, plosif): grain 5 ms tanpa perubahan -> desis bersih
//   - flatten>0 : jarak grain ditarik ke f0 tetap -> suara monoton = Robot yang jelas
//
//  Latensi tetap ~ 1/f0min * (1.25 + 1.5 + 0.15) + 12 sampel  (~35 ms @ 85 Hz).
//  Naikkan f0min ke 100 -> ~30 ms.
// -----------------------------------------------------------------------------
class PsolaShifter {
 public:
  static constexpr float kRfMin = 0.80f, kRfMax = 1.40f;
  static constexpr float kPitchMin = 0.60f, kPitchMax = 2.20f;

  void init(float fs, float f0min = 65.f, float f0max = 520.f) {
    fs_ = fs;
    f0min = std::max(f0min, 65.f);
    decFac_ = std::max(1, (int)lroundf(fs / 4000.f));
    const float decRate = fs / (float)decFac_;
    lagMin_ = std::max(3, (int)floorf(decRate / f0max));
    lagMax_ = (int)ceilf(decRate / f0min) + 1;
    hopDec_ = std::max(4, (int)lroundf(0.005f * decRate));
    tu_ = 0.005f * fs;
    ncStride_ = std::max(1, (int)(fs / 16000.f + 0.5f));
    t0Default_ = fs / 115.f;
    flatS_ = fs / 110.f;
    const float T0max = fs / f0min;
    const float trackerLead = 0.5f * (float)(kLw + lagMax_) * (float)decFac_;
    const float grainLead = T0max / kRfMin;
    lat_ = (int)ceilf(std::max(trackerLead, grainLead) + 1.5f * T0max + 0.15f * T0max + 12.f);
    for (int i = 0; i <= 1024; ++i) hannTab_[i] = 0.5f + 0.5f * cosf(kPi * (float)i / 1024.f);
    lp900_.lowpass(fs, 900.f);
    reset();
  }

  void reset() {
    std::memset(in_, 0, sizeof(in_));
    std::memset(lp_, 0, sizeof(lp_));
    std::memset(ola_, 0, sizeof(ola_));
    std::memset(decBuf_, 0, sizeof(decBuf_));
    lp900_.reset(); pre1_.reset(); pre2_.reset();
    wpos_ = 0; emitted_ = -lat_; ts_ = 0.0;
    decCnt_ = hopCnt_ = 0; decW_ = 0;
    voiced_ = false; onCnt_ = offCnt_ = 0; t0s_ = t0Default_;
    med_[0] = med_[1] = med_[2] = t0Default_;
    hist_[0] = {INT64_MIN / 2, t0Default_, false};
    histW_ = 1;
    chainValid_ = haveNext_ = false; mCur_ = mNext_ = 0.0;
    preFormant_ = -1.f; preOn_ = false;
  }

  // Aman dipanggil dari thread UI (atomic). pitch 0.6..2.2, formant 0.8..1.4.
  void setParams(float pitch, float formant, float flatten = 0.f, float flatHz = 110.f) {
    aPitch_.store(std::min(std::max(pitch, kPitchMin), kPitchMax), std::memory_order_relaxed);
    aFormant_.store(std::min(std::max(formant, kRfMin), kRfMax), std::memory_order_relaxed);
    aFlatten_.store(std::min(std::max(flatten, 0.f), 1.f), std::memory_order_relaxed);
    aFlatHz_.store(std::min(std::max(flatHz, 70.f), 300.f), std::memory_order_relaxed);
  }
  int latencySamples() const { return lat_; }

  // in/out boleh alias (in-place). n bebas; dipecah internal per 256 sampel.
  void process(const float* in, float* out, int n) {
    while (n > 0) {
      const int c = std::min(n, kChunk);
      float tmp[kChunk];
      std::memcpy(tmp, in, sizeof(float) * c);
      processChunk(tmp, out, c);
      in += c; out += c; n -= c;
    }
  }

 private:
  // ---------- ukuran buffer (power of 2) ----------
  static constexpr int kInSize = 8192, kInMask = kInSize - 1;
  static constexpr int kOlaSize = 4096, kOlaMask = kOlaSize - 1;
  static constexpr int kDecSize = 256, kDecMask = kDecSize - 1;
  static constexpr int kHistSize = 64, kHistMask = kHistSize - 1;
  static constexpr int kChunk = 256;
  static constexpr int kLw = 96;  // 24 ms @ 4 kHz, lebih stabil untuk F0 rendah

  struct Hist { int64_t t; float T0; bool voiced; };

  // ---------- util ----------
  static inline float hermite(float ym1, float y0, float y1, float y2, float x) {
    const float c1 = 0.5f * (y1 - ym1);
    const float c2 = ym1 - 2.5f * y0 + 2.f * y1 - 0.5f * y2;
    const float c3 = 0.5f * (y2 - ym1) + 1.5f * (y0 - y1);
    return ((c3 * x + c2) * x + c1) * x + y0;
  }
  inline float hann(float u) const {
    const float a = fabsf(u);
    if (a >= 1.f) return 0.f;
    const float p = a * 1024.f; const int i = (int)p; const float f = p - (float)i;
    return hannTab_[i] + f * (hannTab_[i + 1] - hannTab_[i]);
  }
  inline float inAt(int64_t i) const { return in_[(uint32_t)i & kInMask]; }
  inline float lpAt(int64_t i) const { return lp_[(uint32_t)i & kInMask]; }

  const Hist& histAt(int64_t pos) const {
    const int n = std::min(histW_, kHistSize);
    int i = 0;
    for (; i < n; ++i) {
      const Hist& h = hist_[(uint32_t)(histW_ - 1 - i) & kHistMask];
      if (h.t <= pos) return h;
    }
    return hist_[(uint32_t)(histW_ - n) & kHistMask];
  }

  // ---------- pre-LPF anti-aliasing (hanya kalau formant > 1) ----------
  void updatePreFilter() {
    preFormant_ = formant_;
    if (formant_ > 1.02f) {
      const float fc = std::min(0.45f * fs_ / formant_, 0.42f * fs_);
      pre1_.lowpass(fs_, fc, 0.5412f);   // Butterworth 4th order = 2 biquad
      pre2_.lowpass(fs_, fc, 1.3065f);
      preOn_ = true;
    } else {
      preOn_ = false;
    }
  }

  // ---------- ingest 1 sampel ----------
  inline void ingest(float x) {
    const float xs = preOn_ ? pre2_.process(pre1_.process(x)) : x;
    const uint32_t k = (uint32_t)wpos_ & kInMask;
    in_[k] = xs;
    const float l = lp900_.process(xs);
    lp_[k] = l;
    ++wpos_;
    if (++decCnt_ >= decFac_) {
      decCnt_ = 0;
      decBuf_[(uint32_t)decW_ & kDecMask] = l;
      ++decW_;
      if (++hopCnt_ >= hopDec_) { hopCnt_ = 0; analyzeHop(); }
    }
  }

  // ---------- tracker pitch: NSDF (McLeod), tiap 5 ms ----------
  void analyzeHop() {
    const int tauLo = lagMin_ - 1, tauHi = lagMax_ + 1;
    if (decW_ < kLw + tauHi + 2) return;
    float seg[kLw + 100];
    const int segLen = kLw + tauHi;
    const int64_t s = decW_ - segLen;
    for (int i = 0; i < segLen; ++i) seg[i] = decBuf_[(uint32_t)(s + i) & kDecMask];

    float ex = 0.f;
    for (int j = 0; j < kLw; ++j) ex += seg[j] * seg[j];

    float conf = 0.f, tauBest = 0.f;
    if (ex > 1e-8f * kLw) {
      float r[100];
      for (int tau = tauLo; tau <= tauHi; ++tau) {
        float xy = 0.f, yy = 0.f;
        const float* y = seg + tau;
        for (int j = 0; j < kLw; ++j) { xy += seg[j] * y[j]; yy += y[j] * y[j]; }
        r[tau] = 2.f * xy / (ex + yy + 1e-12f);
      }
      float maxPk = 0.f;
      for (int tau = lagMin_; tau <= lagMax_; ++tau)
        if (r[tau] > r[tau - 1] && r[tau] >= r[tau + 1] && r[tau] > maxPk) maxPk = r[tau];
      if (maxPk > 0.2f) {
        for (int tau = lagMin_; tau <= lagMax_; ++tau) {
          if (r[tau] > r[tau - 1] && r[tau] >= r[tau + 1] && r[tau] >= 0.9f * maxPk) {
            const float d = r[tau - 1] - 2.f * r[tau] + r[tau + 1];
            const float fr = (d < -1e-9f) ? 0.5f * (r[tau - 1] - r[tau + 1]) / d : 0.f;
            tauBest = (float)tau + std::min(std::max(fr, -0.5f), 0.5f);
            conf = r[tau];
            break;
          }
        }
      }
    }

    // --- histeresis voiced/unvoiced
    const bool strong = conf >= 0.52f, weak = conf >= 0.38f;
    if (!voiced_) {
      if (strong) { if (++onCnt_ >= 2) { voiced_ = true; offCnt_ = 0; } } else onCnt_ = 0;
    } else {
      if (!weak) { if (++offCnt_ >= 3) { voiced_ = false; onCnt_ = 0; } } else offCnt_ = 0;
    }

    // --- smoothing T0: tolak lompatan oktaf, median-3, one-pole
    if (voiced_ && weak && tauBest > 0.f) {
      float t = tauBest * (float)decFac_;
      const float ratio = t / t0s_;
      if ((ratio > 1.6f || ratio < 0.62f) && conf < 0.85f) t = t0s_;
      med_[0] = med_[1]; med_[1] = med_[2]; med_[2] = t;
      const float a = med_[0], b = med_[1], c = med_[2];
      const float med = std::max(std::min(a, b), std::min(std::max(a, b), c));
      t0s_ = 0.5f * t0s_ + 0.5f * med;
    }

    Hist& h = hist_[(uint32_t)histW_ & kHistMask];
    h.t = wpos_ - (int64_t)((kLw + lagMax_) * decFac_ / 2);  // titik tengah jendela analisis
    h.T0 = t0s_;
    h.voiced = voiced_;
    ++histW_;
  }

  // ---------- pitch mark: waveform similarity (NCC) di sinyal LPF ----------
  void initChain(double ts, float T0) {
    int64_t lo = (int64_t)ts - (int64_t)T0, hi = (int64_t)ts, best = hi;
    float bv = -1.f;
    for (int64_t i = lo; i <= hi; ++i) {
      const float v = fabsf(lpAt(i));
      if (v > bv) { bv = v; best = i; }
    }
    mCur_ = (double)best; haveNext_ = false; chainValid_ = true;
  }

  bool computeNextMark() {
    const float T0 = histAt((int64_t)mCur_).T0;
    const int h = (int)(0.5f * T0 + 0.5f);
    const int Wd = std::min(100, std::max(2, (int)(0.15f * T0)));
    const int Tn = (int)(T0 + 0.5f);
    const int64_t rc = (int64_t)floor(mCur_ + 0.5);
    if (rc + Tn + Wd + h + 3 >= wpos_) return false;  // data belum siap
    const int st = ncStride_;
    const uint32_t ra = (uint32_t)(rc - h);
    float er = 1e-12f;
    for (int t = 0; t < 2 * h; t += st) { const float a = lp_[(ra + t) & kInMask]; er += a * a; }
    float v[2 * 100 + 3];
    int bi = 0; float bv = -2.f;
    for (int d = -Wd; d <= Wd; ++d) {
      const uint32_t ca = (uint32_t)(rc + Tn + d - h);
      float xy = 0.f, ey = 1e-12f;
      for (int t = 0; t < 2 * h; t += st) {
        const float a = lp_[(ra + t) & kInMask], b = lp_[(ca + t) & kInMask];
        xy += a * b; ey += b * b;
      }
      const float n = xy / sqrtf(er * ey);
      v[d + Wd] = n;
      if (n > bv) { bv = n; bi = d + Wd; }
    }
    float fr = 0.f;
    if (bi > 0 && bi < 2 * Wd) {
      const float d2 = v[bi - 1] - 2.f * v[bi] + v[bi + 1];
      if (d2 < -1e-9f) fr = std::min(std::max(0.5f * (v[bi - 1] - v[bi + 1]) / d2, -0.5f), 0.5f);
    }
    mNext_ = mCur_ + (double)(Tn + (bi - Wd)) + (double)fr;
    return true;
  }

  void advanceChain(double ts, float T0) {
    if (!chainValid_ || ts - mCur_ > 3.0 * T0 || mCur_ - ts > 3.0 * T0) initChain(ts, T0);
    for (int g = 0; g < 8; ++g) {
      if (!haveNext_) { if (!computeNextMark()) break; haveNext_ = true; }
      if (mNext_ <= ts) { mCur_ = mNext_; haveNext_ = false; } else break;
    }
  }

  // ---------- 1 grain: baca input (Hermite), window Hann, OLA ----------
  void emitGrain(double m, double ts, float Hout, float rf, float g) {
    int64_t j0 = (int64_t)ceil(ts - Hout), j1 = (int64_t)floor(ts + Hout);
    if (j0 < emitted_) j0 = emitted_;  // jangan nulis ke slot yang sudah dikirim
    const float invH = 1.f / Hout;
    for (int64_t j = j0; j <= j1; ++j) {
      const double dj = (double)j - ts;
      const float w = hann((float)dj * invH);
      const double rp = m + dj * (double)rf;
      const int64_t i0 = (int64_t)floor(rp);
      const float f = (float)(rp - (double)i0);
      const float s = hermite(inAt(i0 - 1), inAt(i0), inAt(i0 + 1), inAt(i0 + 2), f);
      ola_[(uint32_t)j & kOlaMask] += s * w * g;
    }
  }

  void synthesizeUpTo(int64_t eEnd) {
    for (int guard = 0; guard < 64; ++guard) {
      const Hist& H = histAt((int64_t)ts_);
      double m; float S, Hout, rf;
      if (H.voiced) {
        const float T0 = H.T0;
        advanceChain(ts_, T0);
        const float sNat = T0 / pitch_;
        S = (flatten_ > 0.001f) ? powf(sNat, 1.f - flatten_) * powf(flatS_, flatten_) : sNat;
        rf = formant_;
        Hout = T0 / rf;
        m = mCur_;
      } else {
        chainValid_ = false;
        S = Hout = tu_; rf = 1.f; m = ts_;
      }
      if (ts_ - (double)Hout >= (double)eEnd) break;
      emitGrain(m, ts_, Hout, rf, std::min(S / Hout, 2.5f));
      ts_ += (double)S;
    }
  }

  void processChunk(const float* in, float* out, int n) {
    pitch_ = aPitch_.load(std::memory_order_relaxed);
    formant_ = aFormant_.load(std::memory_order_relaxed);
    flatten_ = aFlatten_.load(std::memory_order_relaxed);
    flatS_ = fs_ / aFlatHz_.load(std::memory_order_relaxed);
    if (formant_ != preFormant_) updatePreFilter();

    for (int i = 0; i < n; ++i) ingest(in[i]);
    const int64_t eEnd = wpos_ - lat_;
    synthesizeUpTo(eEnd);
    for (int i = 0; i < n; ++i) {
      const uint32_t k = (uint32_t)(eEnd - n + i) & kOlaMask;
      out[i] = ola_[k];
      ola_[k] = 0.f;
    }
    emitted_ = eEnd;
  }

  // ---------- state ----------
  float fs_ = 16000.f;
  int decFac_ = 4, lagMin_ = 13, lagMax_ = 50, hopDec_ = 20, ncStride_ = 1, lat_ = 600;
  float tu_ = 80.f, t0Default_ = 139.f, flatS_ = 145.f;
  float hannTab_[1025];
  float in_[kInSize], lp_[kInSize], ola_[kOlaSize], decBuf_[kDecSize];
  Hist hist_[kHistSize]; int histW_ = 1;
  Biquad lp900_, pre1_, pre2_; bool preOn_ = false; float preFormant_ = -1.f;
  int64_t wpos_ = 0, emitted_ = 0, decW_ = 0; double ts_ = 0.0;
  int decCnt_ = 0, hopCnt_ = 0;
  bool voiced_ = false; int onCnt_ = 0, offCnt_ = 0; float t0s_ = 139.f, med_[3] = {139.f, 139.f, 139.f};
  bool chainValid_ = false, haveNext_ = false; double mCur_ = 0.0, mNext_ = 0.0;
  float pitch_ = 1.f, formant_ = 1.f, flatten_ = 0.f;
  std::atomic<float> aPitch_{1.f}, aFormant_{1.f}, aFlatten_{0.f}, aFlatHz_{110.f};
};

// -----------------------------------------------------------------------------
// 5. Preset (angka awal buat suara cowok nada sedang, f0 ~ 110-130 Hz)
//    toneSlider -> formant ratio:  rf = 2^(0.5 * tone)   (tone -1..+1 = +-6 semiton)
// -----------------------------------------------------------------------------
inline float toneToFormant(float tone) { return powf(2.f, 0.5f * tone); }

struct Preset {
  const char* name;
  float pitch, tone, flatten, flatHz;
  float hpfHz;
  float chestDb, presDb, airDb;
  float ringMix, radioMix, echoMix;
  float inputGain, makeupGain, gateDb;
};
// tone = formantSt / 6.0f
constexpr Preset kPresets[] = {
  {"Normal",       1.00f,  0.000f,  0.f, 115.f, 75.f,  0.0f, 0.0f,  0.0f, 0.00f, 0.00f, 0.00f, 1.00f, 1.00f, -55.f},
  {"Cowok Berat",  0.80f, -0.400f,  0.f, 115.f, 70.f,  2.25f, 1.50f, 0.20f, 0.00f, 0.00f, 0.00f, 1.02f, 1.00f, -55.f},
  {"Cewek",        1.62f,  0.600f,  0.f, 115.f, 85.f, -0.75f, 2.25f, 1.00f, 0.00f, 0.00f, 0.00f, 1.00f, 1.00f, -55.f},
  {"Robot",        1.00f, -0.100f,  1.f, 145.f, 80.f,  0.2f, 1.3f,  0.3f, 0.14f, 0.18f, 0.02f, 1.00f, 1.00f, -55.f},
  {"Anime",        1.68f,  0.450f,  0.f, 115.f, 90.f, -1.2f, 1.1f,  0.8f, 0.00f, 0.00f, 0.02f, 1.00f, 1.00f, -55.f},
  {"Radio",        1.00f,  0.0667f, 0.f, 115.f, 90.f, -0.7f, 1.8f, -0.6f, 0.00f, 0.82f, 0.01f, 1.00f, 1.00f, -55.f},
  {"Horror",       0.78f, -0.400f,  0.f, 115.f, 70.f,  1.6f, 0.2f, -0.3f, 0.04f, 0.00f, 0.38f, 1.02f, 1.00f, -55.f},
};

/* ---------------------------------------------------------------------------
   URUTAN RANTAI (per blok, di dalam hook read()):

     ScopedFlushToZero ftz;                       // 1x per panggilan
     int16 -> float (/32768)
     mic gain (smooth)  ->  HPF (preset.hpfHz)  ->  VoiceGate::process()
     -> PsolaShifter::process()                   // pitch + formant (+flatten)
     -> EQ bank (chest/presence/air) -> anti-hiss LPF
     -> ring mod (<= 20%, parallel)  -> radio BPF (parallel mix) -> echo
     -> soft limiter -> float -> int16

   Inisialisasi (SEKALI, di luar callback):
     static vcx::VoiceGate gate;  static vcx::PsolaShifter ps;   // static, bukan new di callback
     gate.init(fs);  ps.init(fs, 85.f, 300.f);
     const auto& p = vcx::kPresets[1];
     ps.setParams(p.pitch, vcx::toneToFormant(p.tone), p.flatten, p.flatHz);
--------------------------------------------------------------------------- */

}  // namespace vcx
