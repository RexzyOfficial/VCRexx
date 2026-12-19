// =============================================================================
// vcx_formant_env.h
//   Full-quality C++17 port of MicMask's FormantEnvShifter.kt + MixedFft.kt
//   (Stockham mixed-radix 4/2/3/5 FFT, RealFft, DCT-I, 20-iter True Envelope,
//    exact COLA-free folded Hann^2 overlap-add, raised-cosine Nyquist roll-off,
//    mean-gain removal, frame energy cap, frame-to-frame smoothing).
//
//   Zero heap allocation inside process(): all buffers are sized once in init().
// =============================================================================
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace mm {

// -----------------------------------------------------------------------------
// MixedFft: fixed-length Stockham auto-sort complex FFT (radices 4, 2, 3, 5)
// Forward convention: X[k] = sum x[j] * exp(-2*pi*i*j*k/n), unnormalized.
// -----------------------------------------------------------------------------
class MixedFft {
 public:
  int size() const { return n_; }

  static bool isSmooth(int n) {
    if (n < 1) return false;
    while (n % 2 == 0) n /= 2;
    while (n % 3 == 0) n /= 3;
    while (n % 5 == 0) n /= 5;
    return n == 1;
  }

  void init(int n) {
    n_ = n;
    radices_.clear();
    int r = n;
    while (r % 4 == 0) { radices_.push_back(4); r /= 4; }
    while (r % 2 == 0) { radices_.push_back(2); r /= 2; }
    while (r % 3 == 0) { radices_.push_back(3); r /= 3; }
    while (r % 5 == 0) { radices_.push_back(5); r /= 5; }
    bRe_.assign(n, 0.0);
    bIm_.assign(n, 0.0);
    twRe_.assign(radices_.size(), {});
    twIm_.assign(radices_.size(), {});

    int len = n;
    for (size_t s = 0; s < radices_.size(); ++s) {
      int p = radices_[s];
      int m = len / p;
      twRe_[s].resize(m * (p - 1));
      twIm_[s].resize(m * (p - 1));
      for (int j = 0; j < m; ++j) {
        for (int k = 1; k < p; ++k) {
          double a = -2.0 * kPiD * j * k / len;
          twRe_[s][j * (p - 1) + k - 1] = std::cos(a);
          twIm_[s][j * (p - 1) + k - 1] = std::sin(a);
        }
      }
      len = m;
    }
    for (int i = 0; i < 5; ++i) {
      c5_[i] = std::cos(2.0 * kPiD * i / 5.0);
      s5_[i] = std::sin(2.0 * kPiD * i / 5.0);
    }
  }

  void forward(double* re, double* im) {
    if (n_ <= 1) return;
    double* xr = re;
    double* xi = im;
    double* yr = bRe_.data();
    double* yi = bIm_.data();
    int len = n_;
    int s = 1;

    for (size_t st = 0; st < radices_.size(); ++st) {
      const int p = radices_[st];
      const int m = len / p;
      const double* tr = twRe_[st].data();
      const double* ti = twIm_[st].data();

      if (p == 4) {
        for (int j = 0; j < m; ++j) {
          const double w1r = tr[j * 3],     w1i = ti[j * 3];
          const double w2r = tr[j * 3 + 1], w2i = ti[j * 3 + 1];
          const double w3r = tr[j * 3 + 2], w3i = ti[j * 3 + 2];
          for (int q = 0; q < s; ++q) {
            const int i0 = q + s * j;
            const int i1 = i0 + s * m;
            const int i2 = i1 + s * m;
            const int i3 = i2 + s * m;
            const double a0r = xr[i0], a0i = xi[i0], a1r = xr[i1], a1i = xi[i1];
            const double a2r = xr[i2], a2i = xi[i2], a3r = xr[i3], a3i = xi[i3];
            const double t0r = a0r + a2r, t0i = a0i + a2i;
            const double t1r = a0r - a2r, t1i = a0i - a2i;
            const double t2r = a1r + a3r, t2i = a1i + a3i;
            const double t3r = a1i - a3i, t3i = -(a1r - a3r);
            const int o = q + s * (4 * j);
            yr[o] = t0r + t2r;
            yi[o] = t0i + t2i;
            double vr = t1r + t3r, vi = t1i + t3i;
            yr[o + s] = vr * w1r - vi * w1i;
            yi[o + s] = vr * w1i + vi * w1r;
            vr = t0r - t2r; vi = t0i - t2i;
            yr[o + 2 * s] = vr * w2r - vi * w2i;
            yi[o + 2 * s] = vr * w2i + vi * w2r;
            vr = t1r - t3r; vi = t1i - t3i;
            yr[o + 3 * s] = vr * w3r - vi * w3i;
            yi[o + 3 * s] = vr * w3i + vi * w3r;
          }
        }
      } else if (p == 2) {
        for (int j = 0; j < m; ++j) {
          const double wr = tr[j], wi = ti[j];
          for (int q = 0; q < s; ++q) {
            const int i0 = q + s * j;
            const int i1 = i0 + s * m;
            const double ar = xr[i0], ai = xi[i0];
            const double br = xr[i1], bi = xi[i1];
            const int o = q + s * (2 * j);
            yr[o] = ar + br;
            yi[o] = ai + bi;
            const double vr = ar - br, vi = ai - bi;
            yr[o + s] = vr * wr - vi * wi;
            yi[o + s] = vr * wi + vi * wr;
          }
        }
      } else if (p == 3) {
        static constexpr double c3 = -0.5;
        static constexpr double s3 = 0.86602540378443864676;
        for (int j = 0; j < m; ++j) {
          const double w1r = tr[j * 2],     w1i = ti[j * 2];
          const double w2r = tr[j * 2 + 1], w2i = ti[j * 2 + 1];
          for (int q = 0; q < s; ++q) {
            const int i0 = q + s * j;
            const int i1 = i0 + s * m;
            const int i2 = i1 + s * m;
            const double a0r = xr[i0], a0i = xi[i0];
            const double tr1 = xr[i1] + xr[i2], ti1 = xi[i1] + xi[i2];
            const double dr  = xr[i1] - xr[i2], di  = xi[i1] - xi[i2];
            const double mr  = a0r + c3 * tr1,  mi  = a0i + c3 * ti1;
            const double nr  = s3 * di,         ni  = -s3 * dr;
            const int o = q + s * (3 * j);
            yr[o] = a0r + tr1;
            yi[o] = a0i + ti1;
            double vr = mr + nr, vi = mi + ni;
            yr[o + s] = vr * w1r - vi * w1i;
            yi[o + s] = vr * w1i + vi * w1r;
            vr = mr - nr; vi = mi - ni;
            yr[o + 2 * s] = vr * w2r - vi * w2i;
            yi[o + 2 * s] = vr * w2i + vi * w2r;
          }
        }
      } else {
        // Radix 5 direct DFT
        for (int j = 0; j < m; ++j) {
          for (int q = 0; q < s; ++q) {
            const int o = q + s * (p * j);
            for (int k = 0; k < p; ++k) {
              double sr = 0.0, si = 0.0;
              for (int rr = 0; rr < p; ++rr) {
                const int idx = q + s * (j + rr * m);
                const int e = (rr * k) % p;
                const double c = c5_[e], sn = s5_[e];
                sr += xr[idx] * c + xi[idx] * sn;
                si += xi[idx] * c - xr[idx] * sn;
              }
              if (k == 0) {
                yr[o] = sr;
                yi[o] = si;
              } else {
                const double wr = tr[j * (p - 1) + k - 1];
                const double wi = ti[j * (p - 1) + k - 1];
                yr[o + k * s] = sr * wr - si * wi;
                yi[o + k * s] = sr * wi + si * wr;
              }
            }
          }
        }
      }

      std::swap(xr, yr);
      std::swap(xi, yi);
      len = m;
      s *= p;
    }

    if (xr != re) {
      std::memcpy(re, xr, n_ * sizeof(double));
      std::memcpy(im, xi, n_ * sizeof(double));
    }
  }

 private:
  static constexpr double kPiD = 3.14159265358979323846;
  int n_ = 0;
  std::vector<int> radices_;
  std::vector<std::vector<double>> twRe_, twIm_;
  std::vector<double> bRe_, bIm_;
  double c5_[5] = {0}, s5_[5] = {0};
};

// -----------------------------------------------------------------------------
// RealFft: even-length real FFT using n/2-point MixedFft
// -----------------------------------------------------------------------------
class RealFft {
 public:
  void init(int n) {
    n_ = n;
    h_ = n / 2;
    fft_.init(h_);
    zr_.assign(h_, 0.0);
    zi_.assign(h_, 0.0);
    cw_.resize(h_ + 1);
    sw_.resize(h_ + 1);
    for (int i = 0; i <= h_; ++i) {
      cw_[i] = std::cos(2.0 * kPiD * i / n_);
      sw_[i] = std::sin(2.0 * kPiD * i / n_);
    }
  }

  void forward(const double* x, double* outRe, double* outIm) {
    for (int j = 0; j < h_; ++j) {
      zr_[j] = x[2 * j];
      zi_[j] = x[2 * j + 1];
    }
    fft_.forward(zr_.data(), zi_.data());
    for (int k = 0; k <= h_; ++k) {
      const int a = (k == h_) ? 0 : k;
      const int b = (k == 0) ? 0 : h_ - k;
      const double ar = zr_[a], ai = zi_[a];
      const double br = zr_[b], bi = zi_[b];
      const double er = 0.5 * (ar + br), ei = 0.5 * (ai - bi);
      const double fr = 0.5 * (ai + bi), fi = -0.5 * (ar - br);
      const double c = cw_[k], s = sw_[k];
      outRe[k] = er + c * fr + s * fi;
      outIm[k] = ei + c * fi - s * fr;
    }
  }

  void inverse(const double* re, const double* im, double* out) {
    for (int k = 0; k < h_; ++k) {
      const double xr = re[k], xi = im[k];
      const double yr = re[h_ - k], yi = -im[h_ - k];
      const double er = 0.5 * (xr + yr), ei = 0.5 * (xi + yi);
      const double dr = 0.5 * (xr - yr), di = 0.5 * (xi - yi);
      const double c = cw_[k], s = sw_[k];
      const double fr = dr * c - di * s, fi = dr * s + di * c;
      zr_[k] = er - fi;
      zi_[k] = -(ei + fr);
    }
    fft_.forward(zr_.data(), zi_.data());
    const double g = 1.0 / static_cast<double>(h_);
    for (int j = 0; j < h_; ++j) {
      out[2 * j]     = zr_[j] * g;
      out[2 * j + 1] = -zi_[j] * g;
    }
  }

 private:
  static constexpr double kPiD = 3.14159265358979323846;
  int n_ = 0, h_ = 0;
  MixedFft fft_;
  std::vector<double> zr_, zi_, cw_, sw_;
};

// -----------------------------------------------------------------------------
// Dct1: DCT-I of length m+1 (m even), computed via m-point RealFft
// -----------------------------------------------------------------------------
class Dct1 {
 public:
  void init(int m) {
    m_ = m;
    rf_.init(m);
    y_.assign(m, 0.0);
    yr_.assign(m / 2 + 1, 0.0);
    yi_.assign(m / 2 + 1, 0.0);
    sinT_.resize(m);
    cosT_.resize(m);
    for (int i = 0; i < m; ++i) {
      sinT_[i] = std::sin(kPiD * i / m_);
      cosT_[i] = std::cos(kPiD * i / m_);
    }
  }

  void transform(const double* x, double* out) {
    const double x0 = x[0], xm = x[m_];
    y_[0] = 0.5 * (x0 + xm);
    double e = 0.0;
    for (int j = 1; j < m_; ++j) {
      const double a = x[j], b = x[m_ - j];
      const double d = a - b;
      y_[j] = 0.5 * (a + b) - sinT_[j] * d;
      e += d * cosT_[j];
    }
    rf_.forward(y_.data(), yr_.data(), yi_.data());
    const double half = 0.5 * (x0 - xm);
    const int hm = m_ / 2;
    for (int k = 0; k <= hm; ++k) out[2 * k] = yr_[k];
    out[1] = half + 0.5 * e;
    for (int k = 1; 2 * k + 1 < m_; ++k) {
      e -= 2.0 * yi_[k];
      out[2 * k + 1] = half + 0.5 * e;
    }
  }

 private:
  static constexpr double kPiD = 3.14159265358979323846;
  int m_ = 0;
  RealFft rf_;
  std::vector<double> y_, yr_, yi_, sinT_, cosT_;
};

// -----------------------------------------------------------------------------
// FormantEnvShifter: full-quality True Envelope STFT formant shifter
//   Default matches MicMask exactly:
//     48 kHz -> hop=480 (10 ms), nFft=1920 (40 ms), lifter=48 (1 ms), iters=20, smooth=0.6
//     16 kHz -> hop=160 (10 ms), nFft=640  (40 ms), lifter=16 (1 ms), iters=20, smooth=0.6
// -----------------------------------------------------------------------------
class FormantEnvShifter {
 public:
  void init(float fs, int iters = 20, double smooth = 0.6) {
    sr_ = std::max(8000, std::min(48000, static_cast<int>(std::lround(fs))));
    hop_ = findSmoothHop(sr_);
    nFft_ = hop_ * 4;
    m_ = nFft_ / 2;
    nb_ = m_ + 1;
    lifter_ = std::max(8, std::min(nFft_ / 4 - 1, static_cast<int>(std::lround(sr_ / 1000.0))));
    iters_ = iters;
    smooth_ = smooth;

    win_.resize(nFft_);
    win2_.resize(nFft_);
    for (int i = 0; i < nFft_; ++i) {
      win_[i] = 0.5 - 0.5 * std::cos(2.0 * kPiD * i / nFft_);
      win2_[i] = win_[i] * win_[i];
    }
    den_.assign(hop_, 0.0);
    for (int i = 0; i < nFft_; i += hop_) {
      int lim = std::min(hop_, nFft_ - i);
      for (int k = 0; k < lim; ++k) den_[k] += win2_[i + k];
    }
    for (int k = 0; k < hop_; ++k) {
      if (den_[k] < 1e-8) den_[k] = 1e-8;
    }

    primeFrames_ = (nFft_ - hop_ + hop_ - 1) / hop_;
    rfft_.init(nFft_);
    dct_.init(m_);

    int needRing = nFft_ + primeFrames_ * hop_ + hop_;
    ringSize_ = nextPow2(needRing) << 1;
    mask_ = ringSize_ - 1;
    ring_.assign(ringSize_, 0.0f);

    acc_.assign(nFft_, 0.0);
    outQCap_ = nextPow2(nFft_) << 2;
    outQ_.assign(outQCap_, 0.0f);
    yBuf_.assign(std::max(2048, nFft_), 0.0f);

    fr_.assign(nFft_, 0.0);
    sRe_.assign(nb_, 0.0);
    sIm_.assign(nb_, 0.0);
    lm_.assign(nb_, 0.0);
    env_.assign(nb_, 0.0);
    tmp_.assign(nb_, 0.0);
    cep_.assign(nb_, 0.0);
    envPrev_.assign(nb_, 0.0);
    nenv_.assign(nb_, 0.0);
    wI0_.assign(nb_, 0);
    wFr_.assign(nb_, 0.0);

    xf_.resize(hop_);
    for (int i = 0; i < hop_; ++i) {
      xf_[i] = static_cast<float>(0.5 - 0.5 * std::cos(kPiD * (i + 0.5) / hop_));
    }

    warpAlpha_ = -1.0;
    reset();
  }

  void setSemitones(float st) {
    if (!std::isfinite(st)) st = 0.0f;
    target_ = std::max(-kMaxSemis, std::min(kMaxSemis, st));
  }

  void reset() {
    mode_ = Mode::BYPASS;
    total_ = 0;
    nextEnd_ = 0;
    std::fill(ring_.begin(), ring_.end(), 0.0f);
    std::fill(acc_.begin(), acc_.end(), 0.0);
    qHead_ = 0;
    qLen_ = 0;
    extraDelay_ = 0;
    identityHeld_ = 0;
    envPrevOk_ = false;
    semitones_ = 0.0f;
  }

  int latencySamples() const { return nFft_ - hop_ + extraDelay_; }
  float latencyMs() const { return latencySamples() * 1000.0f / static_cast<float>(sr_); }
  bool active() const { return mode_ == Mode::ACTIVE; }

  // In-place processing of buf[0..len). Zero heap allocation.
  void process(float* buf, int len) {
    if (len <= 0 || nFft_ == 0) return;
    if (len > static_cast<int>(yBuf_.size())) len = static_cast<int>(yBuf_.size());

    const float st = target_;
    const bool identity = std::fabs(st) < kBypassEps;

    if (mode_ == Mode::BYPASS) {
      if (identity) {
        record(buf, len);
        return;
      }
      semitones_ = st;
      prepareWarp(st);
      activate();
      float* y = runActive(buf, len, false);
      const int n = std::min(hop_, len);
      for (int i = 0; i < len; ++i) {
        if (i < n) {
          float g = xf_[i * hop_ / n];
          buf[i] = fin(buf[i]) * (1.0f - g) + y[i] * g;
        } else {
          buf[i] = y[i];
        }
      }
      return;
    }

    // ACTIVE
    semitones_ = identity ? 0.0f : st;
    if (!identity) {
      identityHeld_ = 0;
      prepareWarp(st);
      float* y = runActive(buf, len, false);
      std::memcpy(buf, y, len * sizeof(float));
      return;
    }

    // Back near 0 semitones: return to bypass on silence or after 1 second
    if (quiet(buf, len)) {
      record(buf, len);
      toBypass();
      return;
    }
    float* y = runActive(buf, len, true);
    identityHeld_ += len;
    if (identityHeld_ >= sr_) {
      const int n = std::min(hop_, len);
      for (int i = 0; i < len; ++i) {
        if (i < n) {
          float g = xf_[i * hop_ / n];
          buf[i] = y[i] * (1.0f - g) + fin(buf[i]) * g;
        }
      }
      toBypass();
    } else {
      std::memcpy(buf, y, len * sizeof(float));
    }
  }

 private:
  enum class Mode { BYPASS, ACTIVE };
  static constexpr double kPiD = 3.14159265358979323846;
  static constexpr float kBypassEps = 0.05f;
  static constexpr float kMaxSemis = 12.0f;
  static constexpr double kGainLim = (24.0 / 20.0) * 2.302585092994046; // +/-24 dB
  static constexpr float kQuiet = 1e-3f;

  static int nextPow2(int x) {
    int p = 1;
    while (p < x) p <<= 1;
    return p;
  }

  static int findSmoothHop(int sr) {
    int target = std::max(64, sr / 100);
    // Round to even and search nearest smooth integer where hop is divisible by 2
    // so nFft = 4*hop, m = 2*hop, and m/2 = hop are all 2/3/5-smooth.
    int best = target;
    int bestDist = 1000000;
    for (int d = 0; d <= 64; ++d) {
      int cands[2] = {target + d, target - d};
      for (int c : cands) {
        if (c >= 64 && (c % 2 == 0) && MixedFft::isSmooth(c)) {
          if (d < bestDist) {
            bestDist = d;
            best = c;
            return best;
          }
        }
      }
    }
    return 160;
  }

  static inline float fin(float v) { return std::isfinite(v) ? v : 0.0f; }

  void record(const float* buf, int len) {
    int p = static_cast<int>(total_ & mask_);
    for (int i = 0; i < len; ++i) {
      ring_[p] = fin(buf[i]);
      p = (p + 1) & mask_;
    }
    total_ += len;
  }

  void toBypass() {
    mode_ = Mode::BYPASS;
    std::fill(acc_.begin(), acc_.end(), 0.0);
    qHead_ = 0;
    qLen_ = 0;
    extraDelay_ = 0;
    identityHeld_ = 0;
    envPrevOk_ = false;
  }

  void activate() {
    mode_ = Mode::ACTIVE;
    std::fill(acc_.begin(), acc_.end(), 0.0);
    qHead_ = 0;
    qLen_ = 0;
    extraDelay_ = 0;
    identityHeld_ = 0;
    envPrevOk_ = false;
    for (int j = primeFrames_ - 1; j >= 0; --j) {
      int64_t e = total_ - static_cast<int64_t>(j) * hop_;
      computeFrame(e, false);
      shiftAcc(false);
    }
    nextEnd_ = total_ + hop_;
  }

  float* runActive(const float* buf, int len, bool identity) {
    int i = 0;
    while (i < len) {
      int need = static_cast<int>(nextEnd_ - total_);
      int take = std::min(need, len - i);
      record(buf + i, take);
      i += take;
      if (total_ == nextEnd_) {
        computeFrame(nextEnd_, identity);
        shiftAcc(true);
        nextEnd_ += hop_;
      }
    }
    if (qLen_ < len) {
      int miss = len - qLen_;
      extraDelay_ += miss;
      for (int k = 0; k < miss; ++k) yBuf_[k] = 0.0f;
      pop(yBuf_.data(), miss, qLen_);
    } else {
      pop(yBuf_.data(), 0, len);
    }
    return yBuf_.data();
  }

  void pop(float* dst, int at, int n) {
    for (int k = 0; k < n; ++k) {
      dst[at + k] = outQ_[qHead_];
      qHead_ = (qHead_ + 1) % outQCap_;
    }
    qLen_ -= n;
  }

  void shiftAcc(bool commit) {
    if (commit) {
      if (qLen_ + hop_ <= outQCap_) {
        int p = (qHead_ + qLen_) % outQCap_;
        for (int k = 0; k < hop_; ++k) {
          float v = static_cast<float>(acc_[k] / den_[k]);
          outQ_[p] = fin(v);
          p = (p + 1) % outQCap_;
        }
        qLen_ += hop_;
      }
    }
    std::memmove(acc_.data(), acc_.data() + hop_, (nFft_ - hop_) * sizeof(double));
    std::memset(acc_.data() + (nFft_ - hop_), 0, hop_ * sizeof(double));
  }

  bool quiet(const float* buf, int len) const {
    for (int i = 0; i < len; ++i) {
      if (std::fabs(buf[i]) > kQuiet) return false;
    }
    int d = static_cast<int>(std::min<int64_t>(latencySamples(), total_));
    int p = static_cast<int>((total_ - d) & mask_);
    for (int k = 0; k < d; ++k) {
      if (std::fabs(ring_[p]) > kQuiet) return false;
      p = (p + 1) & mask_;
    }
    for (int k = 0; k < qLen_; ++k) {
      if (std::fabs(outQ_[(qHead_ + k) % outQCap_]) > kQuiet) return false;
    }
    return true;
  }

  void prepareWarp(float st) {
    const double alpha = std::pow(2.0, static_cast<double>(st) / 12.0);
    if (alpha == warpAlpha_) return;
    warpAlpha_ = alpha;
    const double lnA = std::log(alpha);
    for (int k = 0; k < nb_; ++k) {
      double shift = lnA;
      if (alpha < 1.0) {
        double fmax = alpha * m_;
        double lo = 0.7 * fmax;
        if (k >= fmax) shift = 0.0;
        else if (k > lo) shift = lnA * (0.5 + 0.5 * std::cos(kPiD * (k - lo) / (fmax - lo)));
      }
      double pos = static_cast<double>(k) / std::exp(shift);
      if (pos < 0.0) pos = 0.0;
      if (pos > static_cast<double>(m_)) pos = static_cast<double>(m_);
      int i0 = std::min(static_cast<int>(pos), m_ - 1);
      wI0_[k] = i0;
      wFr_[k] = pos - i0;
    }
  }

  void lowpass(const double* src, double* dst) {
    dct_.transform(src, cep_.data());
    std::memset(cep_.data() + (lifter_ + 1), 0, (nb_ - (lifter_ + 1)) * sizeof(double));
    dct_.transform(cep_.data(), dst);
    const double g = 2.0 / static_cast<double>(m_);
    for (int k = 0; k < nb_; ++k) dst[k] *= g;
  }

  void computeFrame(int64_t end, bool identity) {
    int p = static_cast<int>((end - nFft_) & mask_);
    if (identity) {
      for (int i = 0; i < nFft_; ++i) {
        acc_[i] += ring_[p] * win2_[i];
        p = (p + 1) & mask_;
      }
      envPrevOk_ = false;
      return;
    }
    for (int i = 0; i < nFft_; ++i) {
      fr_[i] = ring_[p] * win_[i];
      p = (p + 1) & mask_;
    }
    rfft_.forward(fr_.data(), sRe_.data(), sIm_.data());
    for (int k = 0; k < nb_; ++k) {
      lm_[k] = std::log(std::sqrt(sRe_[k] * sRe_[k] + sIm_[k] * sIm_[k]) + 1e-8);
    }

    // 20-iteration True Envelope
    lowpass(lm_.data(), env_.data());
    for (int it = 0; it < iters_; ++it) {
      for (int k = 0; k < nb_; ++k) {
        tmp_[k] = (lm_[k] > env_[k]) ? lm_[k] : env_[k];
      }
      lowpass(tmp_.data(), env_.data());
    }

    // Frame-to-frame recursive smoothing
    if (smooth_ > 0.0) {
      if (envPrevOk_) {
        for (int k = 0; k < nb_; ++k) {
          env_[k] = smooth_ * envPrev_[k] + (1.0 - smooth_) * env_[k];
        }
      }
      std::memcpy(envPrev_.data(), env_.data(), nb_ * sizeof(double));
      envPrevOk_ = true;
    }

    // Warp envelope and remove mean log-gain
    double mean = 0.0;
    for (int k = 0; k < nb_; ++k) {
      int i0 = wI0_[k];
      double f = wFr_[k];
      double v = env_[i0] + (env_[i0 + 1] - env_[i0]) * f;
      nenv_[k] = v;
      mean += v - env_[k];
    }
    mean /= static_cast<double>(nb_);

    // Apply clamped gain & frame energy cap (attenuate-only)
    double ex = 0.0, ey = 0.0;
    for (int k = 0; k < nb_; ++k) {
      double d = nenv_[k] - env_[k] - mean;
      if (d < -kGainLim) d = -kGainLim;
      if (d > kGainLim) d = kGainLim;
      double g = std::exp(d);
      double p2 = sRe_[k] * sRe_[k] + sIm_[k] * sIm_[k];
      ex += p2;
      ey += p2 * g * g;
      tmp_[k] = g;
    }
    const double cap = (ey > ex && ey > 0.0) ? std::sqrt(ex / ey) : 1.0;
    for (int k = 0; k < nb_; ++k) {
      double g = tmp_[k] * cap;
      sRe_[k] *= g;
      sIm_[k] *= g;
    }
    sIm_[0] = 0.0;
    sIm_[m_] = 0.0;
    rfft_.inverse(sRe_.data(), sIm_.data(), fr_.data());
    for (int i = 0; i < nFft_; ++i) acc_[i] += fr_[i] * win_[i];
  }

  int sr_ = 16000, hop_ = 160, nFft_ = 640, m_ = 320, nb_ = 321;
  int lifter_ = 16, iters_ = 20;
  double smooth_ = 0.6;
  int primeFrames_ = 3;

  std::vector<double> win_, win2_, den_;
  RealFft rfft_;
  Dct1 dct_;

  int ringSize_ = 0, mask_ = 0;
  std::vector<float> ring_;
  int64_t total_ = 0;

  Mode mode_ = Mode::BYPASS;
  int64_t nextEnd_ = 0;
  std::vector<double> acc_;
  std::vector<float> outQ_, yBuf_;
  int outQCap_ = 0, qHead_ = 0, qLen_ = 0;
  int extraDelay_ = 0;
  int64_t identityHeld_ = 0;

  std::vector<double> fr_, sRe_, sIm_, lm_, env_, tmp_, cep_, envPrev_, nenv_;
  bool envPrevOk_ = false;
  std::vector<int> wI0_;
  std::vector<double> wFr_;
  double warpAlpha_ = -1.0;
  std::vector<float> xf_;

  float target_ = 0.0f;
  float semitones_ = 0.0f;
};

// -----------------------------------------------------------------------------
// ZeroPhaseRobot: STFT zero-phase robotizer (matches ffmpeg afftfilt
//   real='hypot(re,im)':imag='0':win_size=512:overlap=0.5 @ 22.05 kHz -> ~86 Hz)
//   Uses (-1)^k bin alternation so the zero-phase pulse sits at Hann center.
// -----------------------------------------------------------------------------
class ZeroPhaseRobot {
 public:
  void init(float fs) {
    sr_ = std::max(8000, std::min(48000, static_cast<int>(std::lround(fs))));
    // Target ~86.13 Hz hop frequency (11.61 ms hop, 23.22 ms window)
    int targetHop = std::max(64, static_cast<int>(std::lround(sr_ / 86.1328125)));
    hop_ = findSmoothHop(targetHop);
    nFft_ = hop_ * 2;
    m_ = nFft_ / 2;
    nb_ = m_ + 1;

    win_.resize(nFft_);
    win2_.resize(nFft_);
    for (int i = 0; i < nFft_; ++i) {
      win_[i] = 0.5 - 0.5 * std::cos(2.0 * kPiD * i / nFft_);
      win2_[i] = win_[i] * win_[i];
    }
    den_.assign(hop_, 0.0);
    for (int i = 0; i < nFft_; i += hop_) {
      int lim = std::min(hop_, nFft_ - i);
      for (int k = 0; k < lim; ++k) den_[k] += win2_[i + k];
    }
    for (int k = 0; k < hop_; ++k) {
      if (den_[k] < 1e-8) den_[k] = 1e-8;
    }

    rfft_.init(nFft_);
    ringSize_ = nextPow2(nFft_ * 2) << 1;
    mask_ = ringSize_ - 1;
    ring_.assign(ringSize_, 0.0f);
    acc_.assign(nFft_, 0.0);
    outQCap_ = nextPow2(nFft_) << 2;
    outQ_.assign(outQCap_, 0.0f);
    yBuf_.assign(std::max(2048, nFft_), 0.0f);
    fr_.assign(nFft_, 0.0);
    sRe_.assign(nb_, 0.0);
    sIm_.assign(nb_, 0.0);
    reset();
  }

  void reset() {
    std::fill(ring_.begin(), ring_.end(), 0.0f);
    std::fill(acc_.begin(), acc_.end(), 0.0);
    total_ = 0;
    nextEnd_ = hop_;
    qHead_ = 0;
    qLen_ = 0;
  }

  float robotHz() const { return static_cast<float>(sr_) / static_cast<float>(hop_); }

  void process(float* buf, int len) {
    if (len <= 0 || nFft_ == 0) return;
    if (len > static_cast<int>(yBuf_.size())) len = static_cast<int>(yBuf_.size());

    int i = 0;
    while (i < len) {
      int need = static_cast<int>(nextEnd_ - total_);
      int take = std::min(need, len - i);
      int p = static_cast<int>(total_ & mask_);
      for (int k = 0; k < take; ++k) {
        float v = buf[i + k];
        ring_[p] = std::isfinite(v) ? v : 0.0f;
        p = (p + 1) & mask_;
      }
      total_ += take;
      i += take;
      if (total_ == nextEnd_) {
        computeFrame(nextEnd_);
        nextEnd_ += hop_;
      }
    }

    if (qLen_ < len) {
      int miss = len - qLen_;
      for (int k = 0; k < miss; ++k) yBuf_[k] = 0.0f;
      pop(yBuf_.data(), miss, qLen_);
    } else {
      pop(yBuf_.data(), 0, len);
    }
    std::memcpy(buf, yBuf_.data(), len * sizeof(float));
  }

 private:
  static constexpr double kPiD = 3.14159265358979323846;

  static int nextPow2(int x) {
    int p = 1;
    while (p < x) p <<= 1;
    return p;
  }

  static int findSmoothHop(int target) {
    for (int d = 0; d <= 64; ++d) {
      int cands[2] = {target + d, target - d};
      for (int c : cands) {
        if (c >= 64 && (c % 2 == 0) && MixedFft::isSmooth(c)) return c;
      }
    }
    return 256;
  }

  void pop(float* dst, int at, int n) {
    for (int k = 0; k < n; ++k) {
      dst[at + k] = outQ_[qHead_];
      qHead_ = (qHead_ + 1) % outQCap_;
    }
    qLen_ -= n;
  }

  void computeFrame(int64_t end) {
    int p = static_cast<int>((end - nFft_) & mask_);
    for (int i = 0; i < nFft_; ++i) {
      fr_[i] = ring_[p] * win_[i];
      p = (p + 1) & mask_;
    }
    rfft_.forward(fr_.data(), sRe_.data(), sIm_.data());
    for (int k = 0; k < nb_; ++k) {
      double mag = std::sqrt(sRe_[k] * sRe_[k] + sIm_[k] * sIm_[k]);
      // Alternate sign (-1)^k to center the zero-phase impulse at nFft/2 (Hann peak)
      sRe_[k] = (k & 1) ? -mag : mag;
      sIm_[k] = 0.0;
    }
    rfft_.inverse(sRe_.data(), sIm_.data(), fr_.data());
    for (int i = 0; i < nFft_; ++i) acc_[i] += fr_[i] * win_[i];

    if (qLen_ + hop_ <= outQCap_) {
      int qp = (qHead_ + qLen_) % outQCap_;
      for (int k = 0; k < hop_; ++k) {
        float v = static_cast<float>(acc_[k] / den_[k]);
        outQ_[qp] = std::isfinite(v) ? v : 0.0f;
        qp = (qp + 1) % outQCap_;
      }
      qLen_ += hop_;
    }
    std::memmove(acc_.data(), acc_.data() + hop_, (nFft_ - hop_) * sizeof(double));
    std::memset(acc_.data() + (nFft_ - hop_), 0, hop_ * sizeof(double));
  }

  int sr_ = 16000, hop_ = 180, nFft_ = 360, m_ = 180, nb_ = 181;
  std::vector<double> win_, win2_, den_, acc_, fr_, sRe_, sIm_;
  RealFft rfft_;
  int ringSize_ = 0, mask_ = 0;
  std::vector<float> ring_, outQ_, yBuf_;
  int outQCap_ = 0, qHead_ = 0, qLen_ = 0;
  int64_t total_ = 0, nextEnd_ = 0;
};

}  // namespace mm
