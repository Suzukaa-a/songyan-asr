#include "../src/speech_internal.h"

#include <cmath>
#include <cstdio>
#include <vector>

namespace {

inline float scalar_gelu(float x) {
  return .5f * x * (1.f + std::erf(.7071067811865475f * x));
}

bool check_gelu_accuracy() {
  // Dense sweep across [-12, 12] plus extreme values and non-multiple-of-8 tail.
  std::vector<float> input;
  input.reserve(24015);
  for (int i = -12000; i <= 12000; ++i) input.push_back(i * 0.001f);
  for (float v : {-100.f, -20.f, -0.0f, 0.0f, 20.f, 100.f, 1e-7f, -1e-7f}) input.push_back(v);

  std::vector<float> out = input;
  songyan::mobile::gelu_block(out.data(), nullptr, 1, static_cast<uint32_t>(out.size()));

  float max_err = 0.f;
  for (size_t i = 0; i < input.size(); ++i) {
    const float ref = scalar_gelu(input[i]);
    const float err = std::abs(out[i] - ref);
    if (!std::isfinite(out[i]) || err >= 1e-5f) {
      std::fprintf(stderr, "gelu_block(1D) mismatch at x=%.6g: got %.8g ref %.8g err %.3e\n",
                   input[i], out[i], ref, err);
      return false;
    }
    if (err > max_err) max_err = err;
  }

  // Multi-row parallel dispatch with bias and non-SIMD-multiple width (485).
  constexpr uint32_t rows = 37, cols = 485;
  std::vector<float> mat(rows * cols), bias(cols);
  for (uint32_t j = 0; j < cols; ++j) bias[j] = (int(j % 29) - 14) * 0.07f;
  for (uint32_t i = 0; i < rows; ++i)
    for (uint32_t j = 0; j < cols; ++j)
      mat[i * cols + j] = (int((i * 131 + j * 17) % 2001) - 1000) * 0.01f;

  std::vector<float> mat_out = mat;
  songyan::mobile::gelu_block(mat_out.data(), bias.data(), rows, cols);
  for (uint32_t i = 0; i < rows; ++i) {
    for (uint32_t j = 0; j < cols; ++j) {
      const float ref = scalar_gelu(mat[i * cols + j] + bias[j]);
      const float err = std::abs(mat_out[i * cols + j] - ref);
      if (!std::isfinite(mat_out[i * cols + j]) || err >= 1e-5f) {
        std::fprintf(stderr, "gelu_block(2D+bias) mismatch at (%u,%u): got %.8g ref %.8g err %.3e\n",
                     i, j, mat_out[i * cols + j], ref, err);
        return false;
      }
      if (err > max_err) max_err = err;
    }
  }
  std::printf("gelu_block max abs error: %.3e\n", max_err);
  return true;
}

bool check_subsample_positions() {
  constexpr uint32_t TOKENS = 13, D = 896;
  const float* p1 = songyan::mobile::subsample_positions();
  const float* p2 = songyan::mobile::subsample_positions();
  if (!p1 || p1 != p2) {
    std::fprintf(stderr, "subsample_positions() did not return a stable cached table\n");
    return false;
  }
  for (uint32_t i = 0; i < D / 2; ++i) {
    const float inv = std::exp((-std::log(10000.f) / (D / 2 - 1)) * i);
    for (uint32_t t = 0; t < TOKENS; ++t) {
      const float expected_sin = std::sin(t * inv);
      const float expected_cos = std::cos(t * inv);
      if (std::abs(p1[t * D + i] - expected_sin) > 1e-6f ||
          std::abs(p1[t * D + D / 2 + i] - expected_cos) > 1e-6f) {
        std::fprintf(stderr, "subsample_positions() mismatch at t=%u i=%u\n", t, i);
        return false;
      }
    }
  }
  return true;
}

}  // namespace

int main() {
  if (!check_gelu_accuracy()) return 1;
  if (!check_subsample_positions()) return 1;
  return 0;
}
