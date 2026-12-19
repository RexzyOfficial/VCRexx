// =============================================================================
// vcx_micmask_dsp.h
//   C++17 header-only, ZERO heap allocation inside audio callback.
//   Ported from MicMask (GPL-3.0):
//     1. SolaPitchShifter : correlation-aligned Hermite delay-line shifter
//                           (from core/.../SolaPitchShifter.kt) + 4th-order
//                           Butterworth anti-aliasing (from inject/PitchShifter.kt)
//     2. SoftCompressor   : smooth feed-forward vocal compressor (from FxChain.kt)
//     3. EnvelopeLimiter  : 0.5 ms atk / 80 ms rel envelope limiter + C1 softClip
//                           (from inject/FxChain.kt)
// =============================================================================
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace mm {

constexpr float kPi = 3.14159265358979323846f;

struct Biquad {
  float b0 = 1.f, b1 = 0.f, b2 = 0.f, a1 = 0.f, a2 = 0.f, z1 = 0.f, z2 = 0.f;
  void reset() { z1 = z2 = 0.f; }
  void lowpass(float fs, float fc, float q = 0.70710678f) {
    fc = std::min(fc, 0.45f * fs);
    const float w = 2.f * kPi * fc / fs;
    const float c = cosf(w), al = sinf(w) / (2.f * q);
    const float a0 = 1.f + al;
    b0 = ((1.f - c) * 0.5f) / a0;
    b1 = (1.f - c) / a0;
    b2 = b0;
    a1 = (-2.f * c) / a0;
    a2 = (1.f - al) / a0;
  }
  void highpass(float fs, float fc, float q = 0.70710678f) {
    fc = std::max(20.f, std::min(fc, 0.45f * fs));
    const float w = 2.f * kPi * fc / fs;
    const float c = cosf(w), al = sinf(w) / (2.f * q);
    const float a0 = 1.f + al;
    b0 = ((1.f + c) * 0.5f) / a0;
    b1 = -(1.f + c) / a0;
    b2 = b0;
    a1 = (-2.f * c) / a0;
    a2 = (1.f - al) / a0;
  }
  void peaking(float fs, float fc, float q, float gainDb) {
    fc = std::max(20.f, std::min(fc, 0.45f * fs));
    const float A = powf(10.f, gainDb / 40.f);
    const float w = 2.f * kPi * fc / fs;
    const float c = cosf(w), al = sinf(w) / (2.f * q);
    const float a0 = 1.f + al / A;
    b0 = (1.f + al * A) / a0;
    b1 = (-2.f * c) / a0;
    b2 = (1.f - al * A) / a0;
    a1 = (-2.f * c) / a0;
    a2 = (1.f - al / A) / a0;
  }
  inline float process(float x) {
    const float y = b0 * x + z1;
    z1 = b1 * x - a1 * y + z2;
    z2 = b2 * x - a2 * y;
    return y;
  }
};

// -----------------------------------------------------------------------------
// 1. SolaPitchShifter (from MicMask SolaPitchShifter.kt)
//    No pitch tracker, no voiced/unvoiced switching glitches.
//    Works cleanly down to 65-70 Hz Baritone voice and rapid speech.
// -----------------------------------------------------------------------------
class SolaPitchShifter {
 public:
  void init(float fs) {
    sr_ = std::max(8000.f, std::min(48000.f, fs));
    search_ = std::max(64, (int)(sr_ * 0.0125f));  // 12.5 ms covers down to 80 Hz
    corr_ = std::max(32, (int)(sr_ * 0.005f));     // 5 ms NCC window
    xfMax_ = std::max(32, (int)(sr_ * 0.010f));    // 10 ms crossfade
    xfDown_ = std::max(32, (int)(sr_ * 0.010f));
    aaRatio_ = -1.f;
    aaOn_ = false;
    reset();
    updateParams(ratio_);
  }

  void reset() {
    std::memset(ring_, 0, sizeof(ring_));
    aa1_.reset();
    aa2_.reset();
    w_ = 0;
    xfLeft_ = 0;
    xfLen_ = 1;
    dryFade_ = 0;
    fadeToShift_ = true;
    active_ = std::fabs(ratio_ - 1.0f) >= kEps;
    rp_ = active_ ? -static_cast<double>(lo_ + search_ / 2) : 0.0;
    op_ = rp_;
  }

  void setRatio(float r) {
    r = std::max(0.50f, std::min(2.40f, r));
    if (std::fabs(r - ratio_) < 0.001f) return;
    const bool wasOn = std::fabs(ratio_ - 1.0f) >= kEps;
    ratio_ = r;
    const bool on = std::fabs(r - 1.0f) >= kEps;
    updateAntiAlias(r);
    if (on) {
      updateParams(r);
      if (!wasOn) {
        rp_ = static_cast<double>(w_ - (lo_ + search_ / 2));
        xfLeft_ = 0;
        active_ = true;
        dryFade_ = xfMax_;
        fadeToShift_ = true;
      }
    } else if (wasOn) {
      dryFade_ = xfMax_;
      fadeToShift_ = false;
    }
  }

  void process(const float* in, float* out, int n) {
    const bool on = std::fabs(ratio_ - 1.0f) >= kEps;
    if (!on && dryFade_ == 0) {
      for (int i = 0; i < n; ++i) {
        ring_[static_cast<uint32_t>(w_) & kMask] = in[i];
        ++w_;
        out[i] = in[i];
      }
      active_ = false;
      return;
    }

    const double r = static_cast<double>(ratio_);
    for (int i = 0; i < n; ++i) {
      const float dry = in[i];
      const float sIn = aaOn_ ? aa2_.process(aa1_.process(dry)) : dry;
      ring_[static_cast<uint32_t>(w_) & kMask] = sIn;
      ++w_;

      float y = readHermite(rp_);
      if (xfLeft_ > 0) {
        const float t = static_cast<float>(xfLen_ - xfLeft_ + 0.5) / static_cast<float>(xfLen_);
        const float a = 0.5f - 0.5f * cosf(kPi * t);
        y = a * y + (1.f - a) * readHermite(op_);
        op_ += r;
        --xfLeft_;
      }
      rp_ += r;

      const double d = static_cast<double>(w_) - rp_;
      if (xfLeft_ == 0) {
        if (r > 1.0 && d < trig_) jump();
        else if (r < 1.0 && d > dMax_) jump();
      }

      if (dryFade_ > 0) {
        const float t = static_cast<float>(xfMax_ - dryFade_ + 0.5) / static_cast<float>(xfMax_);
        const float a = 0.5f - 0.5f * cosf(kPi * t);
        const float g = fadeToShift_ ? a : (1.f - a);
        y = g * y + (1.f - g) * dry;
        --dryFade_;
      }
      out[i] = y;
    }
    if (!on && dryFade_ == 0) {
      active_ = false;
      xfLeft_ = 0;
    }
  }

 private:
  static constexpr int kRing = 16384;
  static constexpr uint32_t kMask = kRing - 1;
  static constexpr int kGuard = 4;
  static constexpr float kEps = 0.005f;
  static constexpr int kMaxCorr = 512;

  inline float at(int64_t i) const { return ring_[static_cast<uint32_t>(i) & kMask]; }

  inline float readHermite(double p) const {
    const int64_t i = static_cast<int64_t>(std::floor(p));
    const float t = static_cast<float>(p - static_cast<double>(i));
    const float y0 = at(i - 1), y1 = at(i), y2 = at(i + 1), y3 = at(i + 2);
    const float c1 = 0.5f * (y2 - y0);
    const float c2 = y0 - 2.5f * y1 + 2.f * y2 - 0.5f * y3;
    const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + y1;
  }

  void updateAntiAlias(float r) {
    if (std::fabs(r - aaRatio_) < 0.01f) return;
    aaRatio_ = r;
    aaOn_ = r > 1.05f;
    if (!aaOn_) return;
    const float fc = std::max(1800.f, std::min(0.42f * sr_, 0.45f * sr_ / r));
    aa1_.lowpass(sr_, fc, 0.5412f);
    aa2_.lowpass(sr_, fc, 1.3066f);
  }

  void updateParams(float r) {
    if (r > 1.0f) {
      const int dynXf = static_cast<int>(sr_ * 0.0125f / std::max(0.05f, r - 1.0f));
      xf_ = std::min(xfMax_, std::max(static_cast<int>(sr_ / 400.f), dynXf));
      trig_ = static_cast<double>(xf_) * (r - 1.0) + kGuard + r;
      lo_ = std::max(static_cast<int>(trig_ + static_cast<double>(xf_) * (r - 1.0)) + 1, kGuard);
      dMax_ = 0.0;
    } else {
      xf_ = xfMax_;
      lo_ = kGuard + 2;
      trig_ = 0.0;
      dMax_ = static_cast<double>(lo_ + search_ + xfDown_);
    }
  }

  int bestShift(int jLo, int jHi, int sign) const {
    if (jHi <= jLo) return jLo;
    const int corr = std::min(corr_, kMaxCorr);
    const int64_t base = static_cast<int64_t>(std::floor(rp_)) - corr;

    float ref[kMaxCorr];
    double eRef = 0.0;
    for (int k = 0; k < corr; ++k) {
      const float v = at(base + k);
      ref[k] = v;
      eRef += static_cast<double>(v) * v;
    }
    if (eRef < 1e-9) return (jLo + jHi) / 2;

    int best = jLo;
    double bestC = -2.0;
    const int64_t start0 = base + sign * jLo;
    double e = 0.0;
    for (int k = 0; k < corr; ++k) {
      const float v = at(start0 + k);
      e += static_cast<double>(v) * v;
    }

    for (int j = jLo; ; ++j) {
      const int64_t st = base + sign * j;
      double c = 0.0;
      for (int k = 0; k < corr; ++k) {
        c += static_cast<double>(ref[k]) * at(st + k);
      }
      const double ncc = c / std::sqrt(eRef * e + 1e-12);
      if (ncc > bestC) {
        bestC = ncc;
        best = j;
      }
      if (j == jHi) break;
      if (sign < 0) {
        const double add = at(st - 1), sub = at(st + corr - 1);
        e += add * add - sub * sub;
      } else {
        const double add = at(st + corr), sub = at(st);
        e += add * add - sub * sub;
      }
      if (e < 0.0) e = 0.0;
    }
    return best;
  }

  void jump() {
    const double d = static_cast<double>(w_) - rp_;
    double shift = 0.0;
    if (ratio_ > 1.0f) {
      const int jLo = std::max(1, static_cast<int>(lo_ - d) + 1);
      const int j = bestShift(jLo, jLo + search_, -1);
      shift = -static_cast<double>(j);
    } else {
      const int jHi = static_cast<int>(d - lo_);
      const int jLo = std::max(1, jHi - search_);
      const int j = bestShift(jLo, std::max(jLo, jHi), +1);
      shift = static_cast<double>(j);
    }
    op_ = rp_;
    rp_ += shift;
    xfLen_ = xf_;
    xfLeft_ = xf_;
  }

  float sr_ = 16000.f;
  int search_ = 200, corr_ = 80, xfMax_ = 160, xfDown_ = 160;
  int xf_ = 160, lo_ = 6;
  double trig_ = 0.0, dMax_ = 0.0;
  float ring_[kRing] = {0};
  int64_t w_ = 0;
  double rp_ = 0.0, op_ = 0.0;
  int xfLeft_ = 0, xfLen_ = 1;
  int dryFade_ = 0;
  bool fadeToShift_ = true, active_ = false;
  float ratio_ = 1.0f;
  float aaRatio_ = -1.f;
  bool aaOn_ = false;
  Biquad aa1_, aa2_;
};

// -----------------------------------------------------------------------------
// 2. SoftCompressor (ported from MicMask FxChain.kt)
//    Gentle vocal density so Cewek/Cowok Berat stay consistent without high gain
// -----------------------------------------------------------------------------
class SoftCompressor {
 public:
  void init(float fs, float thresholdDb = -18.0f, float ratio = 2.5f) {
    atk_ = expf(-1.f / (0.003f * fs));
    rel_ = expf(-1.f / (0.120f * fs));
    th_ = powf(10.f, thresholdDb / 20.f);
    ratio_ = std::max(1.0f, ratio);
    invRatio_ = 1.0f / ratio_;
    env_ = 0.f;
  }
  inline float process(float x) {
    const float a = std::fabs(x);
    env_ = (a > env_) ? (atk_ * env_ + (1.f - atk_) * a) : (rel_ * env_ + (1.f - rel_) * a);
    if (env_ > th_) {
      const float gain = (th_ * powf(env_ / th_, invRatio_)) / env_;
      return x * gain;
    }
    return x;
  }
 private:
  float atk_ = 0.9f, rel_ = 0.999f, th_ = 0.125f, ratio_ = 2.5f, invRatio_ = 0.4f, env_ = 0.f;
};

// -----------------------------------------------------------------------------
// 3. EnvelopeLimiter + C1 softClip (ported from MicMask FxChain.kt)
//    0.5 ms attack / 80 ms release, ceiling 0.90 -> smooth, zero clicks
// -----------------------------------------------------------------------------
class EnvelopeLimiter {
 public:
  void init(float fs) {
    atk_ = expf(-1.f / (0.0005f * fs));
    rel_ = expf(-1.f / (0.080f * fs));
    env_ = 0.f;
    g_ = 1.f;
  }
  inline float process(float s) {
    const float a = std::fabs(s);
    env_ = (a > env_) ? (a + (env_ - a) * atk_) : (a + (env_ - a) * rel_);
    const float tg = (env_ > kCeil) ? (kCeil / env_) : 1.f;
    g_ = (tg < g_) ? (tg + (g_ - tg) * atk_) : (tg + (g_ - tg) * rel_);
    return softClip(s * g_);
  }
 private:
  static constexpr float kCeil = 0.90f;
  static inline float softClip(float s) {
    const float a = std::fabs(s);
    if (a <= 0.80f) return s;
    const float y = 0.80f + 0.20f * std::tanh((a - 0.80f) / 0.20f);
    return (s < 0.f) ? -y : y;
  }
  float atk_ = 0.9f, rel_ = 0.999f, env_ = 0.f, g_ = 1.f;
};

// -----------------------------------------------------------------------------
// 4. MegaphoneFx (matched to user-verified tes_mega_hard.mp3)
//    HPF 450 Hz + LPF 3800 Hz + horn peak 1800 Hz (+8 dB, Q=1.5)
//    + 22 dB hard-clip + -2 dB output trim
// -----------------------------------------------------------------------------
class MegaphoneFx {
 public:
  void init(float fs) {
    hp_.highpass(fs, 450.f, 0.70710678f);
    lp_.lowpass(fs, 3800.f, 0.70710678f);
    horn_.peaking(fs, 1800.f, 1.5f, 8.0f);
    drive_ = powf(10.f, 22.0f / 20.0f);
    trim_ = powf(10.f, -2.0f / 20.0f);
    reset();
  }
  void reset() { hp_.reset(); lp_.reset(); horn_.reset(); }
  void process(float* buf, int n) {
    for (int i = 0; i < n; ++i) {
      float x = horn_.process(lp_.process(hp_.process(buf[i]))) * drive_;
      if (x > 1.0f) x = 1.0f;
      else if (x < -1.0f) x = -1.0f;
      buf[i] = x * trim_;
    }
  }
 private:
  Biquad hp_, lp_, horn_;
  float drive_ = 12.589f, trim_ = 0.794f;
};

// -----------------------------------------------------------------------------
// 5. TelephoneFx (matched to user-verified tes_telephone.mp3)
//    4th-order HPF 1800 Hz (2x biquad) + LPF 5800 Hz + 16 dB makeup
// -----------------------------------------------------------------------------
class TelephoneFx {
 public:
  void init(float fs) {
    hp1_.highpass(fs, 1800.f, 0.70710678f);
    hp2_.highpass(fs, 1800.f, 0.70710678f);
    lp_.lowpass(fs, 5800.f, 0.70710678f);
    gain_ = powf(10.f, 16.0f / 20.0f);
    reset();
  }
  void reset() { hp1_.reset(); hp2_.reset(); lp_.reset(); }
  void process(float* buf, int n) {
    for (int i = 0; i < n; ++i) {
      float x = lp_.process(hp2_.process(hp1_.process(buf[i]))) * gain_;
      if (x > 0.95f) x = 0.95f;
      else if (x < -0.95f) x = -0.95f;
      buf[i] = x;
    }
  }
 private:
  Biquad hp1_, hp2_, lp_;
  float gain_ = 6.31f;
};

// -----------------------------------------------------------------------------
// 6. CaveReverbFx (matched to user-verified tes_cave.mp3)
//    Multi-tap echo matching ffmpeg aecho=0.8:0.78:60|120|210|330|470:0.45|0.35|0.25|0.18|0.10
// -----------------------------------------------------------------------------
class CaveReverbFx {
 public:
  void init(float fs) {
    sr_ = std::max(8000.f, std::min(48000.f, fs));
    static constexpr float kMs[5] = {60.f, 120.f, 210.f, 330.f, 470.f};
    static constexpr float kDc[5] = {0.45f, 0.35f, 0.25f, 0.18f, 0.10f};
    for (int t = 0; t < 5; ++t) {
      int d = static_cast<int>(sr_ * kMs[t] * 0.001f);
      taps_[t] = std::max(1, std::min(kBufSize - 1, d));
      gains_[t] = kDc[t];
    }
    reset();
  }
  void reset() {
    std::memset(buf_, 0, sizeof(buf_));
    w_ = 0;
  }
  void process(float* data, int n) {
    for (int i = 0; i < n; ++i) {
      const float x = data[i];
      buf_[w_] = x;
      float wet = 0.f;
      for (int t = 0; t < 5; ++t) {
        wet += buf_[(w_ - taps_[t]) & kMask] * gains_[t];
      }
      w_ = (w_ + 1) & kMask;
      data[i] = (x * 0.80f + wet * 0.65f) * 0.78f;
    }
  }
 private:
  static constexpr int kBufSize = 32768;
  static constexpr int kMask = kBufSize - 1;
  float sr_ = 16000.f;
  float buf_[kBufSize] = {0};
  int w_ = 0;
  int taps_[5] = {960, 1920, 3360, 5280, 7520};
  float gains_[5] = {0.45f, 0.35f, 0.25f, 0.18f, 0.10f};
};

}  // namespace mm
