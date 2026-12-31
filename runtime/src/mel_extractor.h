// SPDX-License-Identifier: GPL-3.0-only
// Zero-dependency C++20 Whisper/Qwen3 Log-Mel extractor (N=400 mixed-radix RFFT,
// sparse Slaney Mel filterbank, and L1-resident frame-block tiled writes).

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace songyan::asr {

constexpr int kMelSampleRate = 16000;
constexpr int kMelFftSize = 400; // 25 ms window (exact Whisper/Qwen3 n_fft=400)
constexpr int kMelHopLength = 160; // 10 ms hop (100 Hz)
constexpr int kMelNumBins = kMelFftSize / 2 + 1; // 201 frequency bins
constexpr int kMelHalfFft = kMelFftSize / 2; // 200-point complex FFT
constexpr double kMelPi = 3.141592653589793238462643383279502884;

inline double hz_to_mel_slaney(double hz) {
  constexpr double f_sp = 200.0 / 3.0;
  constexpr double min_log_hz = 1000.0;
  constexpr double min_log_mel = min_log_hz / f_sp;
  const double logstep = std::log(6.4) / 27.0;
  return (hz >= min_log_hz) ? (min_log_mel + std::log(hz / min_log_hz) / logstep) : (hz / f_sp);
}

inline double mel_to_hz_slaney(double mel) {
  constexpr double f_sp = 200.0 / 3.0;
  constexpr double min_log_hz = 1000.0;
  constexpr double min_log_mel = min_log_hz / f_sp;
  const double logstep = std::log(6.4) / 27.0;
  return (mel >= min_log_mel) ? (min_log_hz * std::exp(logstep * (mel - min_log_mel))) : (mel * f_sp);
}

struct SparseMelBand {
  uint16_t k_start = 0;       // First active frequency bin (inclusive)
  uint16_t k_end = 0;         // Last active frequency bin (exclusive)
  uint32_t weight_offset = 0; // Starting index into MelExtractor::mel_weights
};

struct MelExtractor {
  int n_mels = 128;
  std::array<double, kMelFftSize> hann{};
  // Stockham auto-sort 200-point complex FFT twiddles (8 x 5 x 5):
  // Stage 2: radix-5, s=8, length=40 (p=1..4, q=0..7)
  std::array<double, 4 * 8> tw2_re{};
  std::array<double, 4 * 8> tw2_im{};
  // Stage 3: radix-5, s=40, length=200 (p=1..4, q=0..39)
  std::array<double, 4 * 40> tw3_re{};
  std::array<double, 4 * 40> tw3_im{};
  // Real-to-complex unpack twiddles W_400^k = cos(2*pi*k/400) - i*sin(2*pi*k/400) for k=0..99
  std::array<double, 100> rfft_cos{};
  std::array<double, 100> rfft_sin{};
  // Compact sparse Slaney Mel filterbank descriptors and packed non-zero weights
  std::vector<SparseMelBand> mel_bands;
  std::vector<float> mel_weights;

  explicit MelExtractor(int mels) : n_mels(mels), mel_bands(static_cast<size_t>(std::max(0, mels))) {
    // Periodic Hann window matching torch.hann_window(400)
    for (int i = 0; i < kMelFftSize; ++i) {
      hann[static_cast<size_t>(i)] =
          0.5 * (1.0 - std::cos(2.0 * kMelPi * static_cast<double>(i) / static_cast<double>(kMelFftSize)));
    }

    // Precompute Stage 2 twiddles: W_40^(p * q) for p=1..4, q=0..7
    for (int p = 1; p <= 4; ++p) {
      for (int q = 0; q < 8; ++q) {
        const double ang = -2.0 * kMelPi * static_cast<double>(p * q) / 40.0;
        const size_t idx = static_cast<size_t>((p - 1) * 8 + q);
        tw2_re[idx] = std::cos(ang);
        tw2_im[idx] = std::sin(ang);
      }
    }

    // Precompute Stage 3 twiddles: W_200^(p * q) for p=1..4, q=0..39
    for (int p = 1; p <= 4; ++p) {
      for (int q = 0; q < 40; ++q) {
        const double ang = -2.0 * kMelPi * static_cast<double>(p * q) / 200.0;
        const size_t idx = static_cast<size_t>((p - 1) * 40 + q);
        tw3_re[idx] = std::cos(ang);
        tw3_im[idx] = std::sin(ang);
      }
    }

    // Precompute real-to-complex unpack twiddles for k=0..99
    for (int k = 0; k < 100; ++k) {
      const double ang = 2.0 * kMelPi * static_cast<double>(k) / static_cast<double>(kMelFftSize);
      rfft_cos[static_cast<size_t>(k)] = std::cos(ang);
      rfft_sin[static_cast<size_t>(k)] = std::sin(ang);
    }

    // Exact Slaney-normalized triangular Mel filterbank compacted to active [k_start, k_end) spans.
    const double mel_min = hz_to_mel_slaney(0.0);
    const double mel_max = hz_to_mel_slaney(static_cast<double>(kMelSampleRate) * 0.5);
    std::vector<double> f_pts(static_cast<size_t>(n_mels + 2));
    for (int i = 0; i < n_mels + 2; ++i) {
      const double m = mel_min + (mel_max - mel_min) * static_cast<double>(i) / static_cast<double>(n_mels + 1);
      f_pts[static_cast<size_t>(i)] = mel_to_hz_slaney(m);
    }
    mel_weights.reserve(static_cast<size_t>(n_mels) * 4);
    for (int m = 0; m < n_mels; ++m) {
      const double f_l = f_pts[static_cast<size_t>(m)];
      const double f_c = f_pts[static_cast<size_t>(m + 1)];
      const double f_r = f_pts[static_cast<size_t>(m + 2)];
      const double enorm = 2.0 / std::max(f_r - f_l, 1e-6);

      int first_k = -1;
      int last_k = -1;
      float band_w[kMelNumBins];
      for (int k = 0; k < kMelNumBins; ++k) {
        const double freq =
            static_cast<double>(k) * (static_cast<double>(kMelSampleRate) / static_cast<double>(kMelFftSize));
        double w = 0.0;
        if (freq >= f_l && freq <= f_c) {
          w = (freq - f_l) / std::max(f_c - f_l, 1e-6);
        } else if (freq > f_c && freq <= f_r) {
          w = (f_r - freq) / std::max(f_r - f_c, 1e-6);
        }
        const float scaled = static_cast<float>(w * enorm);
        band_w[k] = scaled;
        if (scaled > 0.0f) {
          if (first_k < 0) first_k = k;
          last_k = k;
        }
      }
      SparseMelBand desc{};
      desc.weight_offset = static_cast<uint32_t>(mel_weights.size());
      if (first_k >= 0) {
        desc.k_start = static_cast<uint16_t>(first_k);
        desc.k_end = static_cast<uint16_t>(last_k + 1);
        for (int k = first_k; k <= last_k; ++k) {
          mel_weights.push_back(band_w[k]);
        }
      }
      mel_bands[static_cast<size_t>(m)] = desc;
    }
  }

  // Compute squared magnitude spectrum mag2[0..200] of a 400-sample frame using a
  // zero-dependency 200-point Stockham mixed-radix (8 x 5 x 5) complex FFT.
  void compute_power_spectrum(const float* frame, float* mag2) const {
    constexpr double kInvSqrt2 = 0.70710678118654752440;
    constexpr double kC5_1 = 0.30901699437494742410;  // cos(2*pi/5)
    constexpr double kC5_2 = -0.80901699437494742410; // cos(4*pi/5)
    constexpr double kS5_1 = 0.95105651629515357212;  // sin(2*pi/5)
    constexpr double kS5_2 = 0.58778525229247312917;  // sin(4*pi/5)

    double a_re[kMelHalfFft];
    double a_im[kMelHalfFft];
    double b_re[kMelHalfFft];
    double b_im[kMelHalfFft];

    // Pack 400 Hann-windowed real samples into 200 complex samples: z[m] = x[2m] + i*x[2m+1].
    for (int m = 0; m < kMelHalfFft; ++m) {
      const int n0 = 2 * m;
      a_re[m] = static_cast<double>(frame[n0]) * hann[static_cast<size_t>(n0)];
      a_im[m] = static_cast<double>(frame[n0 + 1]) * hann[static_cast<size_t>(n0 + 1)];
    }

    // Stage 1: radix-8, stride s=1, groups m=25 (no twiddles). a -> b.
    for (int j = 0; j < 25; ++j) {
      const double x0r = a_re[j],       x0i = a_im[j];
      const double x1r = a_re[j + 25],  x1i = a_im[j + 25];
      const double x2r = a_re[j + 50],  x2i = a_im[j + 50];
      const double x3r = a_re[j + 75],  x3i = a_im[j + 75];
      const double x4r = a_re[j + 100], x4i = a_im[j + 100];
      const double x5r = a_re[j + 125], x5i = a_im[j + 125];
      const double x6r = a_re[j + 150], x6i = a_im[j + 150];
      const double x7r = a_re[j + 175], x7i = a_im[j + 175];

      // Even 4-point DFT (x0, x2, x4, x6)
      const double a0r = x0r + x4r, a0i = x0i + x4i;
      const double a1r = x0r - x4r, a1i = x0i - x4i;
      const double a2r = x2r + x6r, a2i = x2i + x6i;
      const double a3r = x2r - x6r, a3i = x2i - x6i;

      const double e0r = a0r + a2r, e0i = a0i + a2i;
      const double e2r = a0r - a2r, e2i = a0i - a2i;
      const double e1r = a1r + a3i, e1i = a1i - a3r;
      const double e3r = a1r - a3i, e3i = a1i + a3r;

      // Odd 4-point DFT (x1, x3, x5, x7)
      const double c0r = x1r + x5r, c0i = x1i + x5i;
      const double c1r = x1r - x5r, c1i = x1i - x5i;
      const double c2r = x3r + x7r, c2i = x3i + x7i;
      const double c3r = x3r - x7r, c3i = x3i - x7i;

      const double o0r = c0r + c2r, o0i = c0i + c2i;
      const double o2r = c0r - c2r, o2i = c0i - c2i;
      const double o1r = c1r + c3i, o1i = c1i - c3r;
      const double o3r = c1r - c3i, o3i = c1i + c3r;

      // Combine with W_8^k
      const double t1r = kInvSqrt2 * (o1r + o1i);
      const double t1i = kInvSqrt2 * (o1i - o1r);
      const double t2r = o2i;
      const double t2i = -o2r;
      const double t3r = kInvSqrt2 * (o3i - o3r);
      const double t3i = -kInvSqrt2 * (o3r + o3i);

      const int out = j * 8;
      b_re[out + 0] = e0r + o0r; b_im[out + 0] = e0i + o0i;
      b_re[out + 4] = e0r - o0r; b_im[out + 4] = e0i - o0i;
      b_re[out + 1] = e1r + t1r; b_im[out + 1] = e1i + t1i;
      b_re[out + 5] = e1r - t1r; b_im[out + 5] = e1i - t1i;
      b_re[out + 2] = e2r + t2r; b_im[out + 2] = e2i + t2i;
      b_re[out + 6] = e2r - t2r; b_im[out + 6] = e2i - t2i;
      b_re[out + 3] = e3r + t3r; b_im[out + 3] = e3i + t3i;
      b_re[out + 7] = e3r - t3r; b_im[out + 7] = e3i - t3i;
    }

    // Stage 2: radix-5, stride s=8, groups m=5. b -> a.
    for (int j = 0; j < 5; ++j) {
      const int in0 = j * 8;
      const int out0 = j * 40;
      for (int q = 0; q < 8; ++q) {
        const double u0r = b_re[in0 + q];
        const double u0i = b_im[in0 + q];

        const double r1 = b_re[in0 + 40 + q],  i1 = b_im[in0 + 40 + q];
        const double r2 = b_re[in0 + 80 + q],  i2 = b_im[in0 + 80 + q];
        const double r3 = b_re[in0 + 120 + q], i3 = b_im[in0 + 120 + q];
        const double r4 = b_re[in0 + 160 + q], i4 = b_im[in0 + 160 + q];

        const double w1r = tw2_re[static_cast<size_t>(q)],      w1i = tw2_im[static_cast<size_t>(q)];
        const double w2r = tw2_re[static_cast<size_t>(8 + q)],  w2i = tw2_im[static_cast<size_t>(8 + q)];
        const double w3r = tw2_re[static_cast<size_t>(16 + q)], w3i = tw2_im[static_cast<size_t>(16 + q)];
        const double w4r = tw2_re[static_cast<size_t>(24 + q)], w4i = tw2_im[static_cast<size_t>(24 + q)];

        const double u1r = r1 * w1r - i1 * w1i, u1i = r1 * w1i + i1 * w1r;
        const double u2r = r2 * w2r - i2 * w2i, u2i = r2 * w2i + i2 * w2r;
        const double u3r = r3 * w3r - i3 * w3i, u3i = r3 * w3i + i3 * w3r;
        const double u4r = r4 * w4r - i4 * w4i, u4i = r4 * w4i + i4 * w4r;

        const double t1r = u1r + u4r, t1i = u1i + u4i;
        const double t2r = u2r + u3r, t2i = u2i + u3i;
        const double t3r = u1r - u4r, t3i = u1i - u4i;
        const double t4r = u2r - u3r, t4i = u2i - u3i;

        a_re[out0 + q] = u0r + t1r + t2r;
        a_im[out0 + q] = u0i + t1i + t2i;

        const double m1r = u0r + kC5_1 * t1r + kC5_2 * t2r;
        const double m1i = u0i + kC5_1 * t1i + kC5_2 * t2i;
        const double m2r = kS5_1 * t3r + kS5_2 * t4r;
        const double m2i = kS5_1 * t3i + kS5_2 * t4i;

        a_re[out0 + 8 + q]  = m1r + m2i; a_im[out0 + 8 + q]  = m1i - m2r;
        a_re[out0 + 32 + q] = m1r - m2i; a_im[out0 + 32 + q] = m1i + m2r;

        const double m3r = u0r + kC5_2 * t1r + kC5_1 * t2r;
        const double m3i = u0i + kC5_2 * t1i + kC5_1 * t2i;
        const double m4r = kS5_2 * t3r - kS5_1 * t4r;
        const double m4i = kS5_2 * t3i - kS5_1 * t4i;

        a_re[out0 + 16 + q] = m3r + m4i; a_im[out0 + 16 + q] = m3i - m4r;
        a_re[out0 + 24 + q] = m3r - m4i; a_im[out0 + 24 + q] = m3i + m4r;
      }
    }

    // Stage 3: radix-5, stride s=40, groups m=1. a -> b.
    for (int q = 0; q < 40; ++q) {
      const double u0r = a_re[q];
      const double u0i = a_im[q];

      const double r1 = a_re[40 + q],  i1 = a_im[40 + q];
      const double r2 = a_re[80 + q],  i2 = a_im[80 + q];
      const double r3 = a_re[120 + q], i3 = a_im[120 + q];
      const double r4 = a_re[160 + q], i4 = a_im[160 + q];

      const double w1r = tw3_re[static_cast<size_t>(q)],       w1i = tw3_im[static_cast<size_t>(q)];
      const double w2r = tw3_re[static_cast<size_t>(40 + q)],  w2i = tw3_im[static_cast<size_t>(40 + q)];
      const double w3r = tw3_re[static_cast<size_t>(80 + q)],  w3i = tw3_im[static_cast<size_t>(80 + q)];
      const double w4r = tw3_re[static_cast<size_t>(120 + q)], w4i = tw3_im[static_cast<size_t>(120 + q)];

      const double u1r = r1 * w1r - i1 * w1i, u1i = r1 * w1i + i1 * w1r;
      const double u2r = r2 * w2r - i2 * w2i, u2i = r2 * w2i + i2 * w2r;
      const double u3r = r3 * w3r - i3 * w3i, u3i = r3 * w3i + i3 * w3r;
      const double u4r = r4 * w4r - i4 * w4i, u4i = r4 * w4i + i4 * w4r;

      const double t1r = u1r + u4r, t1i = u1i + u4i;
      const double t2r = u2r + u3r, t2i = u2i + u3i;
      const double t3r = u1r - u4r, t3i = u1i - u4i;
      const double t4r = u2r - u3r, t4i = u2i - u3i;

      b_re[q] = u0r + t1r + t2r;
      b_im[q] = u0i + t1i + t2i;

      const double m1r = u0r + kC5_1 * t1r + kC5_2 * t2r;
      const double m1i = u0i + kC5_1 * t1i + kC5_2 * t2i;
      const double m2r = kS5_1 * t3r + kS5_2 * t4r;
      const double m2i = kS5_1 * t3i + kS5_2 * t4i;

      b_re[40 + q]  = m1r + m2i; b_im[40 + q]  = m1i - m2r;
      b_re[160 + q] = m1r - m2i; b_im[160 + q] = m1i + m2r;

      const double m3r = u0r + kC5_2 * t1r + kC5_1 * t2r;
      const double m3i = u0i + kC5_2 * t1i + kC5_1 * t2i;
      const double m4r = kS5_2 * t3r - kS5_1 * t4r;
      const double m4i = kS5_2 * t3i - kS5_1 * t4i;

      b_re[80 + q]  = m3r + m4i; b_im[80 + q]  = m3i - m4r;
      b_re[120 + q] = m3r - m4i; b_im[120 + q] = m3i + m4r;
    }

    // Unpack 200-point complex DFT Z[0..199] (in b_re/b_im) to 201 real-FFT power bins mag2[0..200].
    const double dc = b_re[0] + b_im[0];
    const double nyq = b_re[0] - b_im[0];
    mag2[0] = static_cast<float>(dc * dc);
    mag2[kMelHalfFft] = static_cast<float>(nyq * nyq);
    mag2[100] = static_cast<float>(b_re[100] * b_re[100] + b_im[100] * b_im[100]);

    for (int k = 1; k < 100; ++k) {
      const int nk = kMelHalfFft - k;
      const double z1r = b_re[k],  z1i = b_im[k];
      const double z2r = b_re[nk], z2i = b_im[nk];

      const double er = 0.5 * (z1r + z2r);
      const double ei = 0.5 * (z1i - z2i);
      const double or_ = 0.5 * (z1i + z2i);
      const double oi = 0.5 * (z2r - z1r);

      const double ck = rfft_cos[static_cast<size_t>(k)];
      const double sk = rfft_sin[static_cast<size_t>(k)];
      const double tr = ck * or_ + sk * oi;
      const double ti = ck * oi - sk * or_;

      const double x1r = er + tr;
      const double x1i = ei + ti;
      const double x2r = er - tr;
      const double x2i = ei - ti;

      mag2[k] = static_cast<float>(x1r * x1r + x1i * x1i);
      mag2[nk] = static_cast<float>(x2r * x2r + x2i * x2i);
    }
  }

  // Extract full Whisper-compatible [n_mels, T] log-Mel from a PCM utterance (exact center reflect pad).
  template <typename FloatBuf, typename Pool>
  void extract_utterance(
      const std::vector<float>& pcm,
      FloatBuf& out_mel_ft,
      size_t& out_frames,
      Pool& pool,
      float* out_max_log = nullptr,
      size_t max_samples = 0) const {
    const size_t n = (max_samples > 0 && max_samples < pcm.size()) ? max_samples : pcm.size();
    if (n == 0) {
      out_mel_ft.release();
      out_frames = 0;
      if (out_max_log) *out_max_log = -1e30f;
      return;
    }
    constexpr int kPad = kMelFftSize / 2; // 200
    FloatBuf padded;
    padded.assign_zero(n + 2 * kPad);
    for (int i = 0; i < kPad; ++i) {
      const size_t src = std::min(n - 1, static_cast<size_t>(kPad - i));
      padded[static_cast<size_t>(i)] = pcm[src];
      const size_t src_r = (n > static_cast<size_t>(i + 2)) ? (n - 2 - static_cast<size_t>(i)) : 0;
      padded[kPad + n + static_cast<size_t>(i)] = pcm[src_r];
    }
    std::memcpy(padded.data() + kPad, pcm.data(), n * sizeof(float));

    const size_t raw_frames = (padded.size() - kMelFftSize) / kMelHopLength + 1;
    out_frames = raw_frames > 1 ? (raw_frames - 1) : raw_frames;
    out_mel_ft.assign_zero(static_cast<size_t>(n_mels) * out_frames);

    std::vector<float> frame_max(out_frames, -1e30f);
    constexpr size_t kTileFrames = 16;
    constexpr int kStackMaxMels = 128;

    pool.parallel_for(out_frames, [&](size_t t0, size_t t1) {
      float mag2[kMelNumBins];
      float stack_tile[kStackMaxMels * kTileFrames];
      std::vector<float> heap_tile;
      float* tile = stack_tile;
      if (n_mels > kStackMaxMels) {
        heap_tile.resize(static_cast<size_t>(n_mels) * kTileFrames);
        tile = heap_tile.data();
      }
      for (size_t tb = t0; tb < t1; tb += kTileFrames) {
        const size_t tile_len = std::min(kTileFrames, t1 - tb);
        for (size_t dt = 0; dt < tile_len; ++dt) {
          const size_t t = tb + dt;
          const float* frame = padded.data() + t * kMelHopLength;
          compute_power_spectrum(frame, mag2);
          float local_max = -1e30f;
          for (int m = 0; m < n_mels; ++m) {
            const SparseMelBand& band = mel_bands[static_cast<size_t>(m)];
            const float* w = mel_weights.data() + band.weight_offset;
            float sum = 0.0f;
            for (uint16_t k = band.k_start; k < band.k_end; ++k) {
              sum += w[k - band.k_start] * mag2[k];
            }
            const float e = std::max(1e-10f, sum);
            const float lv = std::log10(e);
            tile[static_cast<size_t>(m) * kTileFrames + dt] = lv;
            if (lv > local_max) local_max = lv;
          }
          frame_max[t] = local_max;
        }
        // Flush tile sequentially per Mel band row into [n_mels, out_frames].
        for (int m = 0; m < n_mels; ++m) {
          std::memcpy(
              out_mel_ft.data() + static_cast<size_t>(m) * out_frames + tb,
              tile + static_cast<size_t>(m) * kTileFrames,
              tile_len * sizeof(float));
        }
      }
    });

    float max_log = -1e30f;
    for (float fm : frame_max) {
      if (fm > max_log) max_log = fm;
    }
    if (out_max_log) *out_max_log = max_log;
    const float floor_log = max_log - 8.0f;
    const size_t total = out_mel_ft.size();
    float* mel_ptr = out_mel_ft.data();
    for (size_t i = 0; i < total; ++i) {
      mel_ptr[i] = (std::max(mel_ptr[i], floor_log) + 4.0f) * 0.25f;
    }
  }
};

} // namespace songyan::asr
