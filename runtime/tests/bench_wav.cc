// SPDX-License-Identifier: GPL-3.0-only
// Zero-dependency real-WAV streaming & latency benchmark for SongyanASR (.syasr v1).

#include "songyan_asr.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {

bool read_wav_pcm16_16k(const char* path, std::vector<int16_t>& out_pcm, uint32_t& out_sr) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs) return false;
  char riff[12];
  if (!ifs.read(riff, 12)) return false;
  if (std::memcmp(riff, "RIFF", 4) != 0 || std::memcmp(riff + 8, "WAVE", 4) != 0) return false;

  uint16_t audio_fmt = 0;
  uint16_t channels = 0;
  uint32_t sr = 0;
  uint16_t bits = 0;
  std::vector<uint8_t> raw_data;

  while (ifs) {
    char hdr[8];
    if (!ifs.read(hdr, 8)) break;
    uint32_t sz = 0;
    std::memcpy(&sz, hdr + 4, 4);
    if (std::memcmp(hdr, "fmt ", 4) == 0 && sz >= 16) {
      std::vector<uint8_t> buf(sz);
      if (!ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(sz))) return false;
      std::memcpy(&audio_fmt, buf.data() + 0, 2);
      std::memcpy(&channels, buf.data() + 2, 2);
      std::memcpy(&sr, buf.data() + 4, 4);
      std::memcpy(&bits, buf.data() + 14, 2);
    } else if (std::memcmp(hdr, "data", 4) == 0) {
      raw_data.resize(sz);
      if (!ifs.read(reinterpret_cast<char*>(raw_data.data()), static_cast<std::streamsize>(sz))) return false;
    } else {
      ifs.seekg(static_cast<std::streamoff>(sz), std::ios::cur);
    }
    if (sz & 1u) ifs.seekg(1, std::ios::cur);
  }
  if (audio_fmt != 1 || bits != 16 || channels < 1 || sr == 0 || raw_data.empty()) return false;
  out_sr = sr;
  const size_t n_frames = raw_data.size() / (2u * channels);
  out_pcm.resize(n_frames);
  const auto* src = reinterpret_cast<const int16_t*>(raw_data.data());
  for (size_t i = 0; i < n_frames; ++i) {
    if (channels == 1) {
      out_pcm[i] = src[i];
    } else {
      int32_t acc = 0;
      for (uint16_t c = 0; c < channels; ++c) acc += src[i * channels + c];
      out_pcm[i] = static_cast<int16_t>(acc / channels);
    }
  }
  return true;
}

} // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "Usage: %s <model.syasr> [--threads N] [--context STR] <wav1> [wav2 ...]\n", argv[0]);
    return 1;
  }
  const char* model_path = argv[1];
  int threads = 4;
  bool low_mem = (std::getenv("SYASR_LOW_MEM") != nullptr);
  std::string context;
  std::string postproc_path;
  std::vector<const char*> wavs;
  for (int i = 2; i < argc; ++i) {
    if (std::strcmp(argv[i], "--threads") == 0 && i + 1 < argc) {
      threads = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--low-mem") == 0) {
      low_mem = true;
    } else if (std::strcmp(argv[i], "--context") == 0 && i + 1 < argc) {
      context = argv[++i];
    } else if (std::strcmp(argv[i], "--postproc") == 0 && i + 1 < argc) {
      postproc_path = argv[++i];
    } else {
      wavs.push_back(argv[i]);
    }
  }

  char err[256] = {0};
  auto t_open0 = std::chrono::steady_clock::now();
  syasr_model_t* model = syasr_model_open(model_path, err, sizeof(err));
  auto t_open1 = std::chrono::steady_clock::now();
  if (!model) {
    std::fprintf(stderr, "FAIL: syasr_model_open: %s\n", err);
    return 1;
  }
  syasr_model_info_t info{};
  syasr_model_get_info(model, &info);
  double open_ms = std::chrono::duration<double, std::milli>(t_open1 - t_open0).count();
  std::printf(
      "MODEL: tier=%u enc=%uL*%uD dec=%uL*%uD vocab=%u size=%.2f MB mmap=%.2f ms threads=%d\n",
      info.tier,
      info.enc_layers,
      info.enc_dim,
      info.dec_layers,
      info.dec_dim,
      info.vocab_size,
      static_cast<double>(info.file_size_bytes) / (1024.0 * 1024.0),
      open_ms,
      threads);

  syasr_session_t* session = syasr_session_create(model, threads);
  if (!session) {
    syasr_model_close(model);
    return 1;
  }
  if (low_mem) syasr_session_set_low_memory(session, 1);
  syasr_postproc_t* postproc = nullptr;
  if (!postproc_path.empty()) {
    postproc = syasr_postproc_open(postproc_path.c_str(), err, sizeof(err));
    if (!postproc) {
      std::fprintf(stderr, "WARN: syasr_postproc_open failed: %s\n", err);
    } else {
      syasr_session_set_postproc(session, postproc);
    }
  }

  for (const char* wav_path : wavs) {
    std::vector<int16_t> pcm;
    uint32_t sr = 0;
    if (!read_wav_pcm16_16k(wav_path, pcm, sr)) {
      std::fprintf(stderr, "SKIP: cannot read 16-bit PCM wav: %s\n", wav_path);
      continue;
    }
    const double dur_s = static_cast<double>(pcm.size()) / static_cast<double>(sr);
    syasr_session_begin(session, context.empty() ? nullptr : context.c_str(), SYASR_MODE_SMOOTH);

    constexpr size_t kChunk = 2560; // 160 ms
    char buf[4096];
    std::string last_draft;
    int draft_count = 0;
    auto t_stream0 = std::chrono::steady_clock::now();
    for (size_t off = 0; off < pcm.size(); off += kChunk) {
      const size_t n = std::min(kChunk, pcm.size() - off);
      syasr_stream_result_t res{};
      syasr_session_feed_pcm(session, pcm.data() + off, n, buf, sizeof(buf), &res);
      if (res.kind == SYASR_EVENT_PARTIAL_DRAFT && res.text_len > 0) {
        last_draft.assign(buf, res.text_len);
        draft_count++;
      }
    }
    auto t_stream1 = std::chrono::steady_clock::now();

    size_t smooth_len = 0;
    auto t_fin0 = std::chrono::steady_clock::now();
    syasr_session_finish(session, buf, sizeof(buf), &smooth_len);
    auto t_fin1 = std::chrono::steady_clock::now();
    std::string smooth_text(buf, smooth_len);

    size_t verb_len = 0;
    auto t_rb0 = std::chrono::steady_clock::now();
    syasr_session_rerun_mode(session, SYASR_MODE_VERBATIM, buf, sizeof(buf), &verb_len);
    auto t_rb1 = std::chrono::steady_clock::now();
    std::string verb_text(buf, verb_len);

    double stream_ms = std::chrono::duration<double, std::milli>(t_stream1 - t_stream0).count();
    double fin_ms = std::chrono::duration<double, std::milli>(t_fin1 - t_fin0).count();
    double rb_ms = std::chrono::duration<double, std::milli>(t_rb1 - t_rb0).count();
    double rtf = (fin_ms / 1000.0) / std::max(dur_s, 0.001);

    std::printf(
        "\nFILE: %s (%.2fs @ %u Hz)\n"
        "  stream_feed: %.1f ms (drafts=%d, last_draft=\"%s\")\n"
        "  finish_ms  : %.1f ms (RTF=%.3f)\n"
        "  rollback_ms: %.2f ms\n"
        "  <smooth>   : %s\n"
        "  <verbatim> : %s\n",
        wav_path,
        dur_s,
        sr,
        stream_ms,
        draft_count,
        last_draft.c_str(),
        fin_ms,
        rtf,
        rb_ms,
        smooth_text.c_str(),
        verb_text.c_str());
  }

  syasr_session_destroy(session);
  syasr_model_close(model);
  return 0;
}
