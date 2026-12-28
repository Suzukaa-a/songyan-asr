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
