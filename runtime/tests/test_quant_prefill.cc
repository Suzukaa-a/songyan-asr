// SPDX-License-Identifier: GPL-3.0-only
#include "../src/quantized.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

namespace {

uint16_t to_fp16(float x) {
  uint32_t bits;
  std::memcpy(&bits, &x, sizeof(bits));
  uint32_t sign = (bits >> 16) & 0x8000u;
  int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
  uint32_t mant = bits & 0x7FFFFFu;
  if (exp <= 0) {
    if (exp < -10) return static_cast<uint16_t>(sign);
    mant |= 0x800000u;
    uint32_t shift = static_cast<uint32_t>(14 - exp);
    uint32_t half_m = (mant + (1u << (shift - 1))) >> shift;
    return static_cast<uint16_t>(sign | half_m);
  }
  if (exp >= 31) return static_cast<uint16_t>(sign | 0x7BFFu);
  uint32_t half_m = (mant + 0x1000u) >> 13;
  if (half_m == 0x400u) {
    half_m = 0;
    ++exp;
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7BFFu);
  }
  return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | half_m);
}

bool compare_prefill_vs_multiply(const char* label, const songyan::QMatrix& mat,
                                 const std::vector<uint32_t>& batches, uint32_t seed,
                                 float tol = 1e-4f) {
  std::mt19937 rng(seed);
  std::uniform_real_distribution<float> xdist(-2.5f, 2.5f);
  songyan::QuantScratch scratch_prefill;
  songyan::QuantScratch scratch_ref;
  songyan::QuantScratch scratch_batch_mul;

  for (uint32_t batch : batches) {
    std::vector<float> x(static_cast<size_t>(batch) * mat.cols);
    for (float& v : x) v = xdist(rng);

    std::vector<float> y_prefill(static_cast<size_t>(batch) * mat.rows, 0.0f);
    std::vector<float> y_ref(static_cast<size_t>(batch) * mat.rows, 0.0f);
    std::vector<float> y_batch_mul(static_cast<size_t>(batch) * mat.rows, 0.0f);

    scratch_prefill.prefill(mat, x.data(), y_prefill.data(), batch);
    for (uint32_t b = 0; b < batch; ++b) {
      scratch_ref.multiply(mat, x.data() + static_cast<size_t>(b) * mat.cols,
                           y_ref.data() + static_cast<size_t>(b) * mat.rows, 1);
    }
    scratch_batch_mul.multiply(mat, x.data(), y_batch_mul.data(), batch);

    float max_diff_prefill = 0.0f;
    float max_diff_batch_mul = 0.0f;
    for (size_t i = 0; i < y_ref.size(); ++i) {
      max_diff_prefill = std::max(max_diff_prefill, std::fabs(y_prefill[i] - y_ref[i]));
      max_diff_batch_mul = std::max(max_diff_batch_mul, std::fabs(y_batch_mul[i] - y_ref[i]));
    }
    if (!std::isfinite(max_diff_prefill) || max_diff_prefill > tol) {
      std::fprintf(stderr, "FAIL: %s prefill batch=%u max_diff=%g > tol=%g\n",
                   label, batch, max_diff_prefill, tol);
      return false;
    }
    if (!std::isfinite(max_diff_batch_mul) || max_diff_batch_mul > tol) {
      std::fprintf(stderr, "FAIL: %s multiply(batch) batch=%u max_diff=%g > tol=%g\n",
                   label, batch, max_diff_batch_mul, tol);
      return false;
    }
  }
  return true;
}

bool test_q4g32_variants() {
  const std::vector<uint32_t> batches = {1, 3, 4, 7, 16, 32};
  std::mt19937 rng(101);
  std::uniform_real_distribution<float> sdist(0.002f, 0.08f);
  std::uniform_int_distribution<int> ddist(-12, 12);

  // Test both a small shape and a multithreaded shape (work >= 1,000,000 && rows >= 128).
  const struct { uint32_t rows; uint32_t cols; const char* tag; } shapes[] = {
      {64, 128, "small"},
      {256, 256, "mt"},
  };

  for (const auto& s : shapes) {
    const uint32_t R = s.rows;
    const uint32_t C = s.cols;
    const size_t n_groups = static_cast<size_t>(R) * (C / 32);

    std::vector<uint8_t> data(static_cast<size_t>(R) * (C / 2));
    for (uint8_t& b : data) b = static_cast<uint8_t>(rng() & 0xFFu);

    std::vector<float> scales_f32(n_groups);
    std::vector<uint16_t> scales_f16(n_groups);
    std::vector<int8_t> scale_delta(n_groups);
    for (size_t i = 0; i < n_groups; ++i) {
      scales_f32[i] = sdist(rng);
      scales_f16[i] = to_fp16(scales_f32[i]);
      scale_delta[i] = static_cast<int8_t>(ddist(rng));
    }

    // 1. Q4G32 FP32 scales
    songyan::QMatrix mat_f32{};
    mat_f32.data = data.data();
    mat_f32.scales = scales_f32.data();
    mat_f32.rows = R;
    mat_f32.cols = C;
    mat_f32.group_size = 32;
    mat_f32.is_int4 = true;
    char label[64];
    std::snprintf(label, sizeof(label), "q4g32_fp32_%s", s.tag);
    if (!compare_prefill_vs_multiply(label, mat_f32, batches, 1001)) return false;

    // 2. Q4G32 FP16 scales
    songyan::QMatrix mat_f16{};
    mat_f16.data = data.data();
    mat_f16.scales_f16 = scales_f16.data();
    mat_f16.rows = R;
    mat_f16.cols = C;
    mat_f16.group_size = 32;
    mat_f16.is_int4 = true;
    std::snprintf(label, sizeof(label), "q4g32_fp16_%s", s.tag);
    if (!compare_prefill_vs_multiply(label, mat_f16, batches, 1002)) return false;

    // 3. Q4G32 FP16 scales + has_scale_delta
    songyan::QMatrix mat_delta{};
    mat_delta.data = data.data();
    mat_delta.scale_delta = scale_delta.data();
    mat_delta.scales_f16 = scales_f16.data();
    mat_delta.rows = R;
    mat_delta.cols = C;
    mat_delta.group_size = 32;
    mat_delta.is_int4 = true;
    mat_delta.has_scale_delta = true;
    std::snprintf(label, sizeof(label), "q4g32_delta_%s", s.tag);
    if (!compare_prefill_vs_multiply(label, mat_delta, batches, 1003)) return false;
  }
  return true;
}

bool test_q8_variants() {
  const std::vector<uint32_t> batches = {1, 3, 4, 7, 16, 32};
  std::mt19937 rng(202);
  std::uniform_int_distribution<int> wdist(-128, 127);
  std::uniform_real_distribution<float> sdist(0.001f, 0.05f);

  const struct { uint32_t rows; uint32_t cols; const char* tag; } shapes[] = {
      {64, 173, "tail_small"},
      {256, 256, "aligned_mt"},
      {192, 275, "tail_mt"},
  };

  for (const auto& s : shapes) {
    const uint32_t R = s.rows;
    const uint32_t C = s.cols;
    std::vector<int8_t> data(static_cast<size_t>(R) * C);
    for (int8_t& w : data) w = static_cast<int8_t>(wdist(rng));
    std::vector<float> scales(R);
    for (float& sc : scales) sc = sdist(rng);

    songyan::QMatrix mat{};
    mat.data = reinterpret_cast<const uint8_t*>(data.data());
    mat.scales = scales.data();
    mat.rows = R;
    mat.cols = C;
    mat.is_int4 = false;
    char label[64];
    std::snprintf(label, sizeof(label), "q8_%s", s.tag);
    if (!compare_prefill_vs_multiply(label, mat, batches, 2001)) return false;
  }
  return true;
}

bool test_english_delta_fallback() {
  // Verify QuantScratch::prefill falls back to multiply when m.english.down != nullptr.
  constexpr uint32_t R = 32;  // multiple of 16 for EnglishDelta tiles
  constexpr uint32_t C = 64;
  constexpr uint32_t Rank = 8;
  std::mt19937 rng(303);
  std::uniform_int_distribution<int> wdist(-127, 127);
  std::uniform_real_distribution<float> sdist(0.002f, 0.05f);

  std::vector<uint8_t> data(static_cast<size_t>(R) * (C / 2));
  for (uint8_t& b : data) b = static_cast<uint8_t>(rng() & 0xFFu);
  std::vector<float> scales(static_cast<size_t>(R) * (C / 32));
  for (float& sc : scales) sc = sdist(rng);

  std::vector<int8_t> down(static_cast<size_t>(Rank) * C);
  for (int8_t& w : down) w = static_cast<int8_t>(wdist(rng));
  std::vector<float> down_scales(Rank);
  for (float& sc : down_scales) sc = sdist(rng);

  // R == 32 <= 1600? Wait: add_english_rows uses narrow vs wide layout depending on m.rows <= 1280 or similar;
  // allocate generously sized up buffer with valid tile layout for both narrow and wide paths.
  // Actually let's check Tile<8> size: 16*4 + 8*16 = 192 bytes per 16 rows.
  std::vector<songyan::EnglishDelta::Tile<Rank>> up_tiles(R / 16);
  for (auto& tile : up_tiles) {
    for (float& sc : tile.scales) sc = sdist(rng);
    for (uint32_t k = 0; k < Rank; ++k) {
      for (uint32_t a = 0; a < 16; ++a) {
        tile.weights[k][a] = static_cast<int8_t>(wdist(rng));
      }
    }
  }
  // Also ensure narrow row_bytes layout fits if rows <= 1280 (row_bytes = 4 + 8 = 12 bytes/row -> 384 bytes <= 384 bytes).
  songyan::QMatrix mat{};
  mat.data = data.data();
  mat.scales = scales.data();
  mat.rows = R;
  mat.cols = C;
  mat.group_size = 32;
  mat.is_int4 = true;
  mat.english.down = down.data();
  mat.english.scales = down_scales.data();
  mat.english.up = reinterpret_cast<const uint8_t*>(up_tiles.data());
  mat.english.rank = Rank;

  return compare_prefill_vs_multiply("q4g32_english_delta", mat, {1, 3, 4, 8}, 3001);
}

bool test_large_cols_fallback() {
  // Verify cols > kMaxBatchedCols (5120) falls back cleanly without overflowing stack buffers.
  constexpr uint32_t R = 8;
  constexpr uint32_t C = 5152;
  std::mt19937 rng(404);
  std::uniform_real_distribution<float> sdist(0.002f, 0.05f);

  std::vector<uint8_t> data(static_cast<size_t>(R) * (C / 2));
  for (uint8_t& b : data) b = static_cast<uint8_t>(rng() & 0xFFu);
  std::vector<float> scales(static_cast<size_t>(R) * (C / 32));
  for (float& sc : scales) sc = sdist(rng);

  songyan::QMatrix mat{};
  mat.data = data.data();
  mat.scales = scales.data();
  mat.rows = R;
  mat.cols = C;
  mat.group_size = 32;
  mat.is_int4 = true;

  return compare_prefill_vs_multiply("q4g32_large_cols", mat, {1, 4, 5}, 4001);
}

}  // namespace

int main() {
  if (!test_q4g32_variants()) return 1;
  if (!test_q8_variants()) return 1;
  if (!test_english_delta_fallback()) return 1;
  if (!test_large_cols_fallback()) return 1;
  std::printf("OK: QuantScratch::prefill and batched multiply verified for Q4G32 and Q8!\n");
  return 0;
}
