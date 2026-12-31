// SPDX-License-Identifier: GPL-3.0-only
// Unit tests for MelExtractor: mixed-radix 400-point RFFT, sparse Slaney Mel
// bounds, tiled writes, numerical parity with direct DFT, and determinism.

#include "../src/mel_extractor.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <thread>
#include <vector>

namespace {

struct VecBuf {
  std::vector<float> buf;
  void assign_zero(size_t n) { buf.assign(n, 0.0f); }
  void release() { buf.clear(); }
  float* data() { return buf.data(); }
  const float* data() const { return buf.data(); }
  size_t size() const { return buf.size(); }
  float& operator[](size_t i) { return buf[i]; }
  const float& operator[](size_t i) const { return buf[i]; }
};

struct TestPool {
  int n_threads;
  explicit TestPool(int n) : n_threads(std::max(1, n)) {}

  void parallel_for(size_t total, const std::function<void(size_t, size_t)>& fn) {
    if (total == 0) return;
    if (n_threads == 1 || total < 4) {
      fn(0, total);
      return;
    }
    const size_t chunk = (total + static_cast<size_t>(n_threads) - 1) / static_cast<size_t>(n_threads);
    std::vector<std::thread> workers;
    workers.reserve(static_cast<size_t>(n_threads - 1));
    for (int i = 1; i < n_threads; ++i) {
      const size_t begin = static_cast<size_t>(i) * chunk;
      const size_t end = std::min(total, begin + chunk);
      if (begin < end) {
        workers.emplace_back([&, begin, end]() { fn(begin, end); });
      }
    }
    fn(0, std::min(total, chunk));
    for (auto& w : workers) w.join();
  }
};

// Reference 400-point direct DFT + dense Slaney filterbank.
struct ReferenceMelExtractor {
  int n_mels = 128;
  std::vector<double> hann;
  std::vector<double> dft_cos;
  std::vector<double> dft_sin;
  std::vector<double> mel_fb;

  explicit ReferenceMelExtractor(int mels)
      : n_mels(mels),
        hann(songyan::asr::kMelFftSize),
        dft_cos(songyan::asr::kMelNumBins * songyan::asr::kMelFftSize),
        dft_sin(songyan::asr::kMelNumBins * songyan::asr::kMelFftSize),
        mel_fb(static_cast<size_t>(mels) * songyan::asr::kMelNumBins, 0.0) {
    using namespace songyan::asr;
    for (int i = 0; i < kMelFftSize; ++i) {
      hann[static_cast<size_t>(i)] =
          0.5 * (1.0 - std::cos(2.0 * kMelPi * static_cast<double>(i) / static_cast<double>(kMelFftSize)));
    }
    for (int k = 0; k < kMelNumBins; ++k) {
      const double base = -2.0 * kMelPi * static_cast<double>(k) / static_cast<double>(kMelFftSize);
      for (int n = 0; n < kMelFftSize; ++n) {
        const double ang = base * static_cast<double>(n);
        dft_cos[static_cast<size_t>(k) * kMelFftSize + static_cast<size_t>(n)] =
            std::cos(ang) * hann[static_cast<size_t>(n)];
        dft_sin[static_cast<size_t>(k) * kMelFftSize + static_cast<size_t>(n)] =
            std::sin(ang) * hann[static_cast<size_t>(n)];
      }
    }
    const double mel_min = hz_to_mel_slaney(0.0);
    const double mel_max = hz_to_mel_slaney(static_cast<double>(kMelSampleRate) * 0.5);
    std::vector<double> f_pts(static_cast<size_t>(n_mels + 2));
    for (int i = 0; i < n_mels + 2; ++i) {
      const double m = mel_min + (mel_max - mel_min) * static_cast<double>(i) / static_cast<double>(n_mels + 1);
      f_pts[static_cast<size_t>(i)] = mel_to_hz_slaney(m);
    }
    for (int m = 0; m < n_mels; ++m) {
      const double f_l = f_pts[static_cast<size_t>(m)];
      const double f_c = f_pts[static_cast<size_t>(m + 1)];
      const double f_r = f_pts[static_cast<size_t>(m + 2)];
      const double enorm = 2.0 / std::max(f_r - f_l, 1e-6);
      for (int k = 0; k < kMelNumBins; ++k) {
        const double freq =
            static_cast<double>(k) * (static_cast<double>(kMelSampleRate) / static_cast<double>(kMelFftSize));
        double w = 0.0;
        if (freq >= f_l && freq <= f_c) {
          w = (freq - f_l) / std::max(f_c - f_l, 1e-6);
        } else if (freq > f_c && freq <= f_r) {
          w = (f_r - freq) / std::max(f_r - f_c, 1e-6);
        }
        mel_fb[static_cast<size_t>(m) * kMelNumBins + static_cast<size_t>(k)] = w * enorm;
      }
    }
  }

  void extract_utterance(
      const std::vector<float>& pcm,
      VecBuf& out_mel_ft,
      size_t& out_frames,
      TestPool& pool,
      float* out_max_log = nullptr,
      size_t max_samples = 0) const {
    using namespace songyan::asr;
    const size_t n = (max_samples > 0 && max_samples < pcm.size()) ? max_samples : pcm.size();
    if (n == 0) {
      out_mel_ft.release();
      out_frames = 0;
      if (out_max_log) *out_max_log = -1e30f;
      return;
    }
    constexpr int kPad = kMelFftSize / 2;
    VecBuf padded;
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
    pool.parallel_for(out_frames, [&](size_t t0, size_t t1) {
      double mag2[kMelNumBins];
      for (size_t t = t0; t < t1; ++t) {
        const float* frame = padded.data() + t * kMelHopLength;
        for (int k = 0; k < kMelNumBins; ++k) {
          const double* c_row = dft_cos.data() + static_cast<size_t>(k) * kMelFftSize;
          const double* s_row = dft_sin.data() + static_cast<size_t>(k) * kMelFftSize;
          double re = 0.0;
          double im = 0.0;
          for (int i = 0; i < kMelFftSize; ++i) {
            re += c_row[i] * static_cast<double>(frame[i]);
            im += s_row[i] * static_cast<double>(frame[i]);
          }
          mag2[k] = re * re + im * im;
        }
        float local_max = -1e30f;
        for (int m = 0; m < n_mels; ++m) {
          const double* fb_row = mel_fb.data() + static_cast<size_t>(m) * kMelNumBins;
          double sum = 0.0;
          for (int k = 0; k < kMelNumBins; ++k) sum += fb_row[k] * mag2[k];
          const float e = std::max(1e-10f, static_cast<float>(sum));
          const float lv = std::log10(e);
          out_mel_ft[static_cast<size_t>(m) * out_frames + t] = lv;
          if (lv > local_max) local_max = lv;
        }
        frame_max[t] = local_max;
      }
    });
    float max_log = -1e30f;
    for (float fm : frame_max) {
      if (fm > max_log) max_log = fm;
    }
    if (out_max_log) *out_max_log = max_log;
    const float floor_log = max_log - 8.0f;
    for (size_t i = 0; i < out_mel_ft.size(); ++i) {
      out_mel_ft[i] = (std::max(out_mel_ft[i], floor_log) + 4.0f) * 0.25f;
    }
  }
};

std::vector<float> make_sine_sweep(size_t n_samples) {
  std::vector<float> pcm(n_samples);
  const double dur = std::max(1.0 / 16000.0, static_cast<double>(n_samples) / 16000.0);
  for (size_t i = 0; i < n_samples; ++i) {
    const double t = static_cast<double>(i) / 16000.0;
    const double f = 80.0 + 7500.0 * (t / dur);
    pcm[i] = static_cast<float>(0.5 * std::sin(2.0 * 3.14159265358979323846 * f * t));
  }
  return pcm;
}

std::vector<float> make_speech_like(size_t n_samples) {
  std::vector<float> pcm(n_samples);
  uint32_t rng = 0x12345678u;
  auto next_noise = [&rng]() -> float {
    rng = rng * 1664525u + 1013904223u;
    return (static_cast<float>((rng >> 8) & 0xFFFFu) / 32768.0f) - 1.0f;
  };
  for (size_t i = 0; i < n_samples; ++i) {
    const double t = static_cast<double>(i) / 16000.0;
    const double env = 0.5 + 0.5 * std::sin(2.0 * 3.14159265358979323846 * 3.5 * t);
    const double f0 = 140.0 + 40.0 * std::sin(2.0 * 3.14159265358979323846 * 1.2 * t);
    const double voiced =
        0.35 * std::sin(2.0 * 3.14159265358979323846 * f0 * t) +
        0.25 * std::sin(2.0 * 3.14159265358979323846 * (3.0 * f0) * t) +
        0.15 * std::sin(2.0 * 3.14159265358979323846 * 1850.0 * t) +
        0.08 * std::sin(2.0 * 3.14159265358979323846 * 3200.0 * t);
    pcm[i] = static_cast<float>(env * voiced + 0.04 * next_noise());
  }
  return pcm;
}

bool compare_against_reference(
    const char* name,
    const songyan::asr::MelExtractor& opt,
    const ReferenceMelExtractor& ref,
    const std::vector<float>& pcm,
    size_t max_samples = 0) {
  TestPool pool(4);
  VecBuf out_opt, out_ref;
  size_t frames_opt = 0, frames_ref = 0;
  float max_log_opt = 0.0f, max_log_ref = 0.0f;

  opt.extract_utterance(pcm, out_opt, frames_opt, pool, &max_log_opt, max_samples);
  ref.extract_utterance(pcm, out_ref, frames_ref, pool, &max_log_ref, max_samples);

  if (frames_opt != frames_ref || out_opt.size() != out_ref.size()) {
    std::fprintf(
        stderr,
        "FAIL [%s]: shape mismatch opt=(%zu, %zu) ref=(%zu, %zu)\n",
        name,
        frames_opt,
        out_opt.size(),
        frames_ref,
        out_ref.size());
    return false;
  }

  const float max_log_err = std::fabs(max_log_opt - max_log_ref);
  float max_mel_err = 0.0f;
  for (size_t i = 0; i < out_opt.size(); ++i) {
    const float err = std::fabs(out_opt[i] - out_ref[i]);
    if (err > max_mel_err) max_mel_err = err;
  }

  constexpr float kTol = 1e-5f;
  if (max_log_err > kTol || max_mel_err > kTol) {
    std::fprintf(
        stderr,
        "FAIL [%s]: frames=%zu max_mel_err=%.3e max_log_err=%.3e (tol=%.1e)\n",
        name,
        frames_opt,
        max_mel_err,
        max_log_err,
        kTol);
    return false;
  }
  std::printf(
      "OK [%s]: frames=%zu max_mel_err=%.3e max_log_err=%.3e\n",
      name,
      frames_opt,
      max_mel_err,
      max_log_err);
  return true;
}

bool check_sparse_mel_table(const songyan::asr::MelExtractor& opt) {
  if (opt.mel_bands.size() != 128) {
    std::fprintf(stderr, "FAIL: expected 128 mel bands, got %zu\n", opt.mel_bands.size());
    return false;
  }
  if (opt.mel_weights.size() != 394) {
    std::fprintf(stderr, "FAIL: expected 394 non-zero sparse mel weights, got %zu\n", opt.mel_weights.size());
    return false;
  }
  for (size_t m = 0; m < opt.mel_bands.size(); ++m) {
    const auto& b = opt.mel_bands[m];
    if (b.k_start >= b.k_end || b.k_end > songyan::asr::kMelNumBins) {
      std::fprintf(stderr, "FAIL: invalid bounds for band %zu: [%u, %u)\n", m, b.k_start, b.k_end);
      return false;
    }
    const size_t span = static_cast<size_t>(b.k_end - b.k_start);
    if (static_cast<size_t>(b.weight_offset) + span > opt.mel_weights.size()) {
      std::fprintf(stderr, "FAIL: weight_offset out of range for band %zu\n", m);
      return false;
    }
    for (size_t j = 0; j < span; ++j) {
      if (!(opt.mel_weights[static_cast<size_t>(b.weight_offset) + j] > 0.0f)) {
        std::fprintf(stderr, "FAIL: non-positive sparse weight in band %zu\n", m);
        return false;
      }
    }
  }
  std::printf("OK [sparse_mel_table]: bands=%zu non_zero_weights=%zu\n", opt.mel_bands.size(), opt.mel_weights.size());
  return true;
}

bool check_thread_determinism(const songyan::asr::MelExtractor& opt) {
  const std::vector<float> pcm = make_speech_like(48000); // 3s
  TestPool pool1(1);
  TestPool pool4(4);
  VecBuf out1, out4;
  size_t f1 = 0, f4 = 0;
  float max1 = 0.0f, max4 = 0.0f;

  opt.extract_utterance(pcm, out1, f1, pool1, &max1);
  opt.extract_utterance(pcm, out4, f4, pool4, &max4);

  if (f1 != f4 || out1.size() != out4.size() || max1 != max4 ||
      std::memcmp(out1.data(), out4.data(), out1.size() * sizeof(float)) != 0) {
    std::fprintf(stderr, "FAIL [determinism]: 1-thread and 4-thread outputs differ\n");
    return false;
  }
  std::printf("OK [determinism]: 1-thread and 4-thread outputs are bit-identical (%zu frames)\n", f1);
  return true;
}

} // namespace

int main() {
  const songyan::asr::MelExtractor opt(128);
  const ReferenceMelExtractor ref(128);

  bool ok = true;
  ok &= check_sparse_mel_table(opt);
  ok &= check_thread_determinism(opt);

  // Empty input
  {
    std::vector<float> empty;
    ok &= compare_against_reference("empty", opt, ref, empty);
  }

  // Short (1-frame = 160 samples) across silence, impulse, and speech-like
  {
    std::vector<float> silence_1f(160, 0.0f);
    std::vector<float> impulse_1f(160, 0.0f);
    impulse_1f[0] = 1.0f;
    std::vector<float> speech_1f = make_speech_like(160);
    ok &= compare_against_reference("short_1f_silence", opt, ref, silence_1f);
    ok &= compare_against_reference("short_1f_impulse", opt, ref, impulse_1f);
    ok &= compare_against_reference("short_1f_speech", opt, ref, speech_1f);
  }

  // Medium (3-second = 48,000 samples) across silence, impulse, sine-sweep, speech-like, and max_samples
  {
    std::vector<float> silence_3s(48000, 0.0f);
    std::vector<float> impulse_3s(48000, 0.0f);
    impulse_3s[24000] = 0.95f;
    std::vector<float> sweep_3s = make_sine_sweep(48000);
    std::vector<float> speech_3s = make_speech_like(48000);
    ok &= compare_against_reference("medium_3s_silence", opt, ref, silence_3s);
    ok &= compare_against_reference("medium_3s_impulse", opt, ref, impulse_3s);
    ok &= compare_against_reference("medium_3s_sine_sweep", opt, ref, sweep_3s);
    ok &= compare_against_reference("medium_3s_speech", opt, ref, speech_3s);
    ok &= compare_against_reference("medium_max_samples", opt, ref, speech_3s, 17321);
  }

  // Full (30-second = 480,000 samples)
  {
    std::vector<float> speech_30s = make_speech_like(480000);
    ok &= compare_against_reference("full_30s_speech", opt, ref, speech_30s);
  }

  return ok ? 0 : 1;
}
