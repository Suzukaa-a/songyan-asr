<div align="center">

# songyan-asr

Zero-dependency C++20 on-device speech recognition and text post-processing runtime for Songyan Input Method.

[![License: AGPL-3.0](https://img.shields.io/badge/license-AGPL--3.0-blue)](LICENSE)

English · [简体中文](README.zh-CN.md)

</div>

## Overview

This repository provides the native C++20 inference operators and runtime used by [Songyan for Android](https://github.com/Suzukaa-a/songyan-android) and [Songyan for iOS](https://github.com/Suzukaa-a/songyan-ios) for offline dictation:

- **Speech recognition runtime (`songyan_speech`)**: quantized `mmap` encoder-decoder kernels (`W4G32` / `W8` / `Q4G32` KV cache), streaming recording windowing, voice activity gating, CTC draft preview, and English numeral formatting.
- **Post-processing runtime (`songyan_asr`)**: lightweight on-device punctuation, repetition cleanup, and number formatting (`.sypost`).

Prebuilt offline voice model weights are hosted on Hugging Face under the same AGPL-3.0 license:

- **Model weights**: [Suzukaa-a/songyan-asr](https://huggingface.co/Suzukaa-a/songyan-asr) (`mandarin.syad`, `voice.syav`, `voice.sypost`)

## Benchmarks

Evaluated under identical text normalization and utterance-level macro MER (%) (lower is better; automatic language detection, no oracle language hints). Full details and noise breakdowns are listed on the [Hugging Face model card](https://huggingface.co/Suzukaa-a/songyan-asr).

### Public Multilingual & Code-Switching (1,731 utterances)

| Model | Precision / Size | ASCEND CSW (250) | CS-Dialogue (350) | ASCEND ZH (111) | WenetSpeech-Yue (500) | WenetSpeech-Chuan (120) | ContextASR ZH (200) | ContextASR EN (200) | 7-Split Avg |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Songyan Voice** | **4-bit / 662 MB** | **11.26%** | **10.03%** | 8.13% | **4.95%** | **13.75%** | 4.33% | 14.48% | **9.56%** |
| FireRedASR2-AED (upstream) | FP16 / ~2.3 GB | 13.38% | 11.67% | 9.40% | 5.00% | 14.82% | 4.04% | 14.43% | 10.39% |
| Qwen3-ASR-0.6B | BF16 / ~1.2 GB | 15.38% | 13.30% | 11.73% | 8.40% | 17.69% | 2.70% | 7.23% | 10.92% |
| Qwen3-ASR-1.7B | BF16 / ~3.4 GB | 14.64% | 14.09% | **8.08%** | 6.34% | 15.48% | **1.22%** | **3.85%** | **9.10%** |
| Whisper-large-v3-turbo\* | FP16 / ~1.6 GB | 22.64% | 33.69% | 57.12% | 47.14% | 85.70% | 18.85% | 9.99% | 39.30% |

### Real-World Noise & Opus 12 kbps (1,360 public utterances × 5 scenes)

| Model | Precision / Size | Metro +10 dB | Road +10 dB | Opus 12 kbps | Metro +5 dB + Opus | Road +5 dB + Opus | 5-Scene Avg |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **Songyan Voice** | **4-bit / 662 MB** | **15.92%** | **16.94%** | **17.55%** | **19.91%** | **21.16%** | **18.30%** |
| FireRedASR2-AED (upstream) | FP16 / ~2.3 GB | 17.06% | 18.57% | 19.14% | 25.27% | 25.11% | 21.03% |
| Qwen3-ASR-1.7B | BF16 / ~3.4 GB | 19.23% | 20.29% | 20.44% | 25.77% | 25.31% | 22.21% |
| Qwen3-ASR-0.6B | BF16 / ~1.2 GB | 19.51% | 21.94% | 21.48% | 25.77% | 28.97% | 23.53% |

\* *Whisper-large-v3-turbo uses automatic language detection + OpenCC Traditional-to-Simplified conversion; short Chinese/Cantonese/Sichuan clips trigger occasional language misdetection and repetition loops.*

## Repository Layout

- `runtime/include/` — C ABI headers (`songyan_speech.h`, `songyan_dictation.h`, `songyan_inference.h`, `songyan_asr.h`)
- `runtime/src/` — Zero-dependency C++20 SIMD kernels, quantized operators, streaming scheduler, and post-processing engine
- `runtime/tests/` — Native runtime unit tests and benchmarks
- `runtime/CMakeLists.txt` — CMake build configuration (`songyan_speech`, `songyan_speech_shared`, `songyan_asr`)

## Building and Testing

```bash
cmake -S runtime -B runtime/build -DCMAKE_BUILD_TYPE=Release
cmake --build runtime/build -j
ctest --test-dir runtime/build --output-on-failure
```

## Acknowledgements

Sincere thanks to [FireRedTeam](https://huggingface.co/FireRedTeam) for open-sourcing [FireRedASR2-AED](https://huggingface.co/FireRedTeam/FireRedASR2-AED) ([GitHub](https://github.com/FireRedTeam/FireRedASR2S)). The accompanying offline speech recognition weights are fine-tuned and quantized from FireRedASR2-AED.

## License

Copyright © 2026 Suzukaa-a.

This runtime and the accompanying voice model weights are licensed under the **GNU Affero General Public License v3.0 only (`AGPL-3.0-only`)**. See [LICENSE](LICENSE) for the full text.
