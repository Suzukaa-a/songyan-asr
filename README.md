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
