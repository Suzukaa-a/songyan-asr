// SPDX-License-Identifier: GPL-3.0-only
#include "speech_internal.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <numbers>
#include <string_view>
#include <vector>

namespace {

std::atomic<bool> g_track_allocs{false};
std::atomic<size_t> g_alloc_calls{0};

}  // namespace

void* operator new(size_t size) {
  if (g_track_allocs.load(std::memory_order_relaxed)) {
    g_alloc_calls.fetch_add(1, std::memory_order_relaxed);
  }
  if (void* p = std::malloc(size ? size : 1)) return p;
  throw std::bad_alloc();
}

void* operator new[](size_t size) {
  return ::operator new(size);
}

void operator delete(void* p) noexcept {
  std::free(p);
}

void operator delete[](void* p) noexcept {
  std::free(p);
}

void operator delete(void* p, size_t) noexcept {
  std::free(p);
}

void operator delete[](void* p, size_t) noexcept {
  std::free(p);
}

namespace {

constexpr uint32_t FFT = 400;
constexpr uint32_t BINS = 201;
constexpr uint32_t MEL = 128;
constexpr uint32_t CHUNK = 100;

std::vector<float> make_hann() {
  std::vector<float> h(FFT);
  for (uint32_t j = 0; j < FFT; ++j) {
    h[j] = float(0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * j / FFT));
  }
  return h;
}

// Triangular mel filterbank spanning 0..8000 Hz at 16 kHz sample rate (128x201).
std::vector<float> make_mel_bank() {
  auto hz_to_mel = [](double hz) { return 2595.0 * std::log10(1.0 + hz / 700.0); };
  auto mel_to_hz = [](double m) { return 700.0 * (std::pow(10.0, m / 2595.0) - 1.0); };

  const double f_min = 0.0;
  const double f_max = 8000.0;
  const double mel_min = hz_to_mel(f_min);
  const double mel_max = hz_to_mel(f_max);

  std::vector<double> freqs(MEL + 2);
  for (uint32_t i = 0; i < MEL + 2; ++i) {
    const double m = mel_min + (mel_max - mel_min) * i / (MEL + 1);
    freqs[i] = mel_to_hz(m);
  }

  std::vector<float> bank(MEL * BINS, 0.f);
  for (uint32_t m = 0; m < MEL; ++m) {
    const double left = freqs[m];
    const double center = freqs[m + 1];
    const double right = freqs[m + 2];
    const double enorm = 2.0 / std::max(1e-9, right - left);
    for (uint32_t b = 0; b < BINS; ++b) {
      const double f = 16000.0 * b / FFT;
      double w = 0.0;
      if (f >= left && f <= center && center > left) {
        w = (f - left) / (center - left);
      } else if (f > center && f <= right && right > center) {
        w = (right - f) / (right - center);
      }
      bank[m * BINS + b] = float(w * enorm);
    }
  }
  return bank;
}

// Reference naive 400x201 DFT matching the original Audio::spectrum implementation.
float reference_log_mel_spectrum(const float* pcm, uint32_t samples, uint32_t offset, uint32_t n,
                                 const float* hann, const float* bank, float* out) {
  std::vector<float> cos_tbl(FFT * BINS), sin_tbl(FFT * BINS);
  for (uint32_t k = 0; k < BINS; ++k) {
    for (uint32_t j = 0; j < FFT; ++j) {
      const double angle = (2.0 * std::numbers::pi / FFT) * ((j * k) % FFT);
      cos_tbl[k * FFT + j] = float(std::cos(angle)) * hann[j];
      sin_tbl[k * FFT + j] = float(std::sin(angle)) * hann[j];
    }
  }
  float peak = -10.f;
  for (uint32_t t = 0; t < n; ++t) {
    float frame[FFT], power[BINS];
    for (int j = 0; j < int(FFT); ++j) {
      int a = int(offset + t * 160) + j - int(FFT / 2);
      if (a < 0) a = -a;
      if (a >= int(samples)) a = int(2 * samples) - 2 - a;
      frame[j] = pcm[a];
    }
    for (uint32_t b = 0; b < BINS; ++b) {
      const float re = songyan::mobile::dot(frame, cos_tbl.data() + b * FFT, FFT);
      const float im = songyan::mobile::dot(frame, sin_tbl.data() + b * FFT, FFT);
      power[b] = re * re + im * im;
    }
    for (uint32_t m = 0; m < MEL; ++m) {
      const float v = std::log10(std::max(1.e-10f, songyan::mobile::dot(bank + m * BINS, power, BINS)));
      out[t * MEL + m] = v;
      peak = std::max(peak, v);
    }
  }
  return peak;
}

bool check_case(const char* name, const std::vector<float>& pcm, uint32_t offset, uint32_t n,
                const std::vector<float>& hann, const std::vector<float>& bank, float tol) {
  std::vector<float> expected(size_t(n) * MEL, 0.f);
  std::vector<float> actual(size_t(n) * MEL, 0.f);

  const float ref_peak = reference_log_mel_spectrum(
      pcm.data(), uint32_t(pcm.size()), offset, n, hann.data(), bank.data(), expected.data());
  const float got_peak = songyan::mobile::log_mel_spectrum(
      pcm.data(), uint32_t(pcm.size()), offset, n, hann.data(), bank.data(), actual.data());

  if (!std::isfinite(got_peak)) {
    std::fprintf(stderr, "FAIL [%s]: non-finite peak %f\n", name, got_peak);
    return false;
  }
  const float peak_err = std::fabs(got_peak - ref_peak);
  float max_mel_err = 0.f;
  size_t worst_idx = 0;
  float worst_got = 0.f, worst_ref = 0.f;
  for (size_t i = 0; i < expected.size(); ++i) {
    if (!std::isfinite(actual[i])) {
      std::fprintf(stderr, "FAIL [%s]: non-finite value at %zu: %f\n", name, i, actual[i]);
      return false;
    }
    // Normalize identically to Audio::mel / Audio::Pending::features.
    const float got_norm = (std::max(actual[i], got_peak - 8.f) + 4.f) * 0.25f;
    const float ref_norm = (std::max(expected[i], ref_peak - 8.f) + 4.f) * 0.25f;
    const float err = std::fabs(got_norm - ref_norm);
    if (err > max_mel_err) {
      max_mel_err = err;
      worst_idx = i;
      worst_got = got_norm;
      worst_ref = ref_norm;
    }
  }
  if (max_mel_err > tol || peak_err > tol) {
    std::fprintf(stderr, "FAIL [%s]: max_mel_err=%.3e (at %zu: got=%f ref=%f), peak_err=%.3e (tol=%.1e)\n",
                 name, max_mel_err, worst_idx, worst_got, worst_ref, peak_err, tol);
    return false;
  }
  std::printf("PASS [%s]: max_mel_err=%.3e peak_err=%.3e\n", name, max_mel_err, peak_err);
  return true;
}

int run_bench(const std::vector<float>& hann, const std::vector<float>& bank) {
  constexpr uint32_t kChunks = 35;
  constexpr uint32_t kLookahead = FFT / 2 - 160;
  constexpr uint32_t kLeft = FFT / 2;
  constexpr uint32_t kChunkSamples = kLeft + CHUNK * 160 + kLookahead;

  // Deterministic 1-second chunk PCM with mixed tones + noise.
  std::vector<float> pcm(kChunkSamples);
  uint32_t state = 0x12345678u;
  for (uint32_t i = 0; i < kChunkSamples; ++i) {
    state = state * 1664525u + 1013904223u;
    const float noise = (float(state >> 8) * (1.f / 16777216.f) - 0.5f) * 0.2f;
    pcm[i] = 0.4f * std::sin(2.f * float(std::numbers::pi) * 440.f * i / 16000.f) + noise;
  }
  std::vector<float> out(size_t(kChunks) * CHUNK * MEL, 0.f);

  // Warmup static plan initialization once before timing.
  float warmup_out[MEL];
  (void)songyan::mobile::log_mel_spectrum(pcm.data(), kChunkSamples, kLeft, 1, hann.data(), bank.data(), warmup_out);

  const auto t0 = std::chrono::steady_clock::now();
  float peak = -10.f;
  for (uint32_t c = 0; c < kChunks; ++c) {
    peak = std::max(peak, songyan::mobile::log_mel_spectrum(
        pcm.data(), kChunkSamples, kLeft, CHUNK, hann.data(), bank.data(), out.data() + size_t(c) * CHUNK * MEL));
  }
  const auto t1 = std::chrono::steady_clock::now();
  const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
  std::printf("BENCH: %u chunks (%u frames) in %.3f ms (%.3f ms/chunk, peak=%.6f)\n",
              kChunks, kChunks * CHUNK, ms, ms / kChunks, peak);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  const auto hann = make_hann();
  const auto bank = make_mel_bank();

  if (argc >= 2 && std::string_view(argv[1]) == "--bench") {
    return run_bench(hann, bank);
  }

  constexpr float kTol = 1e-5f;
  bool ok = true;

  // 1. Edge case: n == 0 must return -10.f.
  {
    const float dummy = 0.f;
    const float peak = songyan::mobile::log_mel_spectrum(&dummy, 1, 0, 0, hann.data(), bank.data(), nullptr);
    if (peak != -10.f) {
      std::fprintf(stderr, "FAIL [n==0]: expected -10.f, got %f\n", peak);
      ok = false;
    } else {
      std::printf("PASS [n==0]: peak=%.1f\n", peak);
    }
  }

  // 2. Silence.
  {
    std::vector<float> silence(16000, 0.f);
    ok &= check_case("silence", silence, 0, 100, hann, bank, kTol);
  }

  // 3. Impulse.
  {
    std::vector<float> impulse(16000, 0.f);
    impulse[0] = 1.f;
    impulse[800] = -0.75f;
    impulse[15999] = 0.5f;
    ok &= check_case("impulse", impulse, 0, 100, hann, bank, kTol);
  }

  // 4. Sine wave (single tone + multi-tone).
  {
    std::vector<float> sine(16000);
    for (uint32_t i = 0; i < sine.size(); ++i) {
      sine[i] = 0.5f * std::sin(2.f * float(std::numbers::pi) * 440.f * i / 16000.f) +
                0.25f * std::sin(2.f * float(std::numbers::pi) * 1760.f * i / 16000.f);
    }
    ok &= check_case("sine", sine, 0, 100, hann, bank, kTol);
  }

  // 5. Pseudo-random noise.
  {
    std::vector<float> noise(16000);
    uint32_t state = 0x9e3779b9u;
    for (uint32_t i = 0; i < noise.size(); ++i) {
      state = state * 1664525u + 1013904223u;
      noise[i] = float(state >> 8) * (2.f / 16777216.f) - 1.f;
    }
    ok &= check_case("noise", noise, 0, 100, hann, bank, kTol);

    // 6. Streaming chunk offset (matches Audio::Pending::advance).
    ok &= check_case("streaming_offset", noise, FFT / 2, 95, hann, bank, kTol);

    // Verify prefix determinism between full buffer and sliced streaming chunk.
    constexpr uint32_t kLeft = FFT / 2;
    constexpr uint32_t kLookahead = FFT / 2 - 160;
    constexpr uint32_t kChunkFrames = 50;
    const uint32_t start_frame = 20;
    const uint32_t slice_start = start_frame * 160 - kLeft;
    const uint32_t slice_count = kLeft + kChunkFrames * 160 + kLookahead;
    std::vector<float> full_out(100 * MEL), chunk_out(kChunkFrames * MEL);
    songyan::mobile::log_mel_spectrum(noise.data(), uint32_t(noise.size()), 0, 100,
                                      hann.data(), bank.data(), full_out.data());
    songyan::mobile::log_mel_spectrum(noise.data() + slice_start, slice_count, kLeft, kChunkFrames,
                                      hann.data(), bank.data(), chunk_out.data());
    bool exact = true;
    for (size_t i = 0; i < chunk_out.size(); ++i) {
      if (chunk_out[i] != full_out[size_t(start_frame) * MEL + i]) {
        std::fprintf(stderr, "FAIL [prefix_determinism]: mismatch at %zu (%f vs %f)\n",
                     i, chunk_out[i], full_out[size_t(start_frame) * MEL + i]);
        exact = false;
        break;
      }
    }
    if (exact) std::printf("PASS [prefix_determinism]: bit-exact match\n");
    ok &= exact;
  }

  // 7. Zero per-call heap allocations check.
  {
    std::vector<float> pcm(16000, 0.25f);
    std::vector<float> out(CHUNK * MEL, 0.f);
    // Warmup once.
    (void)songyan::mobile::log_mel_spectrum(pcm.data(), uint32_t(pcm.size()), 0, CHUNK,
                                            hann.data(), bank.data(), out.data());
    g_alloc_calls.store(0, std::memory_order_relaxed);
    g_track_allocs.store(true, std::memory_order_relaxed);
    for (int i = 0; i < 5; ++i) {
      (void)songyan::mobile::log_mel_spectrum(pcm.data(), uint32_t(pcm.size()), 0, CHUNK,
                                              hann.data(), bank.data(), out.data());
    }
    g_track_allocs.store(false, std::memory_order_relaxed);
    const size_t allocs = g_alloc_calls.load(std::memory_order_relaxed);
    if (allocs != 0) {
      std::fprintf(stderr, "FAIL [zero_alloc]: expected 0 heap allocations, saw %zu\n", allocs);
      ok = false;
    } else {
      std::printf("PASS [zero_alloc]: 0 heap allocations across 5 chunks\n");
    }
  }

  return ok ? 0 : 1;
}
