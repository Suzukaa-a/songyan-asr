<div align="center">

# 松烟语音运行时（songyan-asr）

面向松烟输入法的零依赖 C++20 端侧离线语音识别与后处理算子运行时。

[![License: AGPL-3.0](https://img.shields.io/badge/license-AGPL--3.0-blue)](LICENSE)

[English](README.md) · 简体中文

</div>

## 简介

本仓库提供 [松烟 Android 版](https://github.com/Suzukaa-a/songyan-android) 与 [松烟 iOS 版](https://github.com/Suzukaa-a/songyan-ios) 共用的离线语音 C++20 推理算子与运行时：

- **语音识别运行时（`songyan_speech`）**：只读 `mmap` 量化算子（`W4G32` / `W8` / `Q4G32` KV 缓存）、流式录音调度、语音活动门控、实时预览草稿与英语数字格式化，支持普通话、英语、粤语与中英混说。
- **后处理运行时（`songyan_asr`）**：端侧标点、口语整理与数字格式处理（`.sypost`）。

离线语音模型权重发布于 Hugging Face，同样采用 AGPL-3.0 许可：

- **模型权重**：[Suzukaa-a/songyan-asr](https://huggingface.co/Suzukaa-a/songyan-asr)（`mandarin.syad`、`voice.syav`、`voice.sypost`）

## 评测对比

全部模型使用**完全一致的文本归一化与逐句宏平均 MER（%）**评测（越低越好；自动语种检测，不提供人工语种标签）。

### 1. 公开多语种与中英混说基准（1,731 条录音）

| 模型 | 精度 / 体积 | ASCEND 混说 (250) | CS-Dialogue (350) | ASCEND 普通话 (111) | WenetSpeech 粤语 (500) | WenetSpeech 四川 (120) | ContextASR 中文 (200) | ContextASR 英文 (200) | 七组均值 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **松烟语音（Songyan Voice）** | **4-bit / 662 MB** | **11.26%** | **10.03%** | 8.13% | **4.95%** | **13.75%** | 4.33% | 14.48% | **9.56%** |
| FireRedASR2-AED（上游原版） | FP16 / ~2.3 GB | 13.38% | 11.67% | 9.40% | 5.00% | 14.82% | 4.04% | 14.43% | 10.39% |
| Qwen3-ASR-0.6B | BF16 / ~1.2 GB | 15.38% | 13.30% | 11.73% | 8.40% | 17.69% | 2.70% | 7.23% | 10.92% |
| Qwen3-ASR-1.7B | BF16 / ~3.4 GB | 14.64% | 14.09% | **8.08%** | 6.34% | 15.48% | **1.22%** | **3.85%** | **9.10%** |
| Whisper-large-v3-turbo\* | FP16 / ~1.6 GB | 22.64% | 33.69% | 57.12% | 47.14% | 85.70% | 18.85% | 9.99% | 39.30% |

### 2. 真实噪声与 Opus 12 kbps 压缩压测（1,360 条公开录音 × 5 种工况）

| 模型 | 精度 / 体积 | 地铁 +10 dB | 道路 +10 dB | Opus 12 kbps | 地铁 +5 dB + Opus | 道路 +5 dB + Opus | 五工况均值 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **松烟语音（Songyan Voice）** | **4-bit / 662 MB** | **15.92%** | **16.94%** | **17.55%** | **19.91%** | **21.16%** | **18.30%** |
| FireRedASR2-AED（上游原版） | FP16 / ~2.3 GB | 17.06% | 18.57% | 19.14% | 25.27% | 25.11% | 21.03% |
| Qwen3-ASR-1.7B | BF16 / ~3.4 GB | 19.23% | 20.29% | 20.44% | 25.77% | 25.31% | 22.21% |
| Qwen3-ASR-0.6B | BF16 / ~1.2 GB | 19.51% | 21.94% | 21.48% | 25.77% | 28.97% | 23.53% |

\* *Whisper-large-v3-turbo 采用默认自动语种检测并经 OpenCC 繁转简；在短句普通话、粤语与四川话上存在偶发语种误判与复读幻觉，导致宏平均 MER 偏高。*

## 目录结构

- `runtime/include/` — C 接口头文件（`songyan_speech.h`、`songyan_dictation.h`、`songyan_inference.h`、`songyan_asr.h`）
- `runtime/src/` — 零依赖 C++20 SIMD 量化算子、流式录音与路由调度、后处理引擎
- `runtime/tests/` — 原生运行时单元测试与基准程序
- `runtime/CMakeLists.txt` — CMake 构建配置（`songyan_speech`、`songyan_speech_shared`、`songyan_asr`）

## 编译与测试

```bash
cmake -S runtime -B runtime/build -DCMAKE_BUILD_TYPE=Release
cmake --build runtime/build -j
ctest --test-dir runtime/build --output-on-failure
```

## 致谢

衷心感谢 [FireRedTeam](https://huggingface.co/FireRedTeam) 开源的 [FireRedASR2-AED](https://huggingface.co/FireRedTeam/FireRedASR2-AED)（[GitHub](https://github.com/FireRedTeam/FireRedASR2S)）。配套离线语音识别模型权重基于 FireRedASR2-AED 微调与量化而来。

## 许可

Copyright © 2026 Suzukaa-a。

本仓库算子源码与配套模型权重均采用 **GNU Affero General Public License v3.0 only（`AGPL-3.0-only`）** 许可，全文见 [LICENSE](LICENSE)。
