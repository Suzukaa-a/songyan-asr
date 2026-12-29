# AGENTS.md

This file documents the local build and test commands that match `.github/workflows/ci.yml`.
Run these checks before opening or updating a pull request.

## C++ Runtime (Model-Free Build & Tests)

Builds `songyan_speech`, `songyan_speech_shared`, `songyan_asr` (with `-Werror`), `test_syasr_runtime`, and `syasr_bench`, and runs the model-free `syasr_runtime_smoke` test:

```bash
cmake -S runtime -B runtime/build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
cmake --build runtime/build --parallel
ctest --test-dir runtime/build --output-on-failure
```

To match a specific CI compiler leg on Linux, pass `-DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++` or `-DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++`. Omit `-DCMAKE_CXX_COMPILER_LAUNCHER=ccache` if `ccache` is not installed locally.

## Guardrails

- Preserve `-Werror` on `songyan_asr` in `runtime/CMakeLists.txt`. Do not disable compiler warnings to make builds pass.
- Do not download model weights (`*.syad`, `*.syav`, `*.sypost`) in CI or commit them to git.
