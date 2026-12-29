# AGENTS.md

Guidance for contributors and coding agents working in `songyan-asr`. See [README.md](README.md) for runtime overview and benchmark methodology.

## Pre-commit setup

Install [`pre-commit`](https://pre-commit.com/) and register the repository hooks once after cloning:

```bash
pre-commit install
```

Run all configured hooks across the entire repository:

```bash
pre-commit run --all-files
```

The default `pre-commit` stage runs fast checks on staged files:
- Trailing whitespace, end-of-file newline, merge-conflict markers, YAML, and JSON syntax checks.
- CMake and C++ hygiene checks (UTF-8, LF endings, balanced CMake parentheses/quotes, required CMake declarations) on `runtime/CMakeLists.txt` and `runtime/` C++ sources.

Full C++ compilation and `ctest` execution are excluded from `pre-commit` to keep commits fast and should be run before pushing or opening a pull request.

## Local build and test commands

| Command | Purpose | Notes |
| --- | --- | --- |
| `cmake -S runtime -B runtime/build -DCMAKE_BUILD_TYPE=Release` | Configures the C++20 runtime (`songyan_speech`, `songyan_speech_shared`, `songyan_asr`) | Requires CMake >= 3.22 and a C++20 compiler. |
| `cmake --build runtime/build -j` | Compiles all runtime libraries, `test_syasr_runtime`, and `syasr_bench` | `songyan_asr` builds with `-Wall -Wextra -Werror` on non-MSVC compilers. |
| `ctest --test-dir runtime/build --output-on-failure` | Runs `syasr_runtime_smoke` unit tests | Fast (<1s after build). |

## CI status

`songyan-asr` does not currently configure a GitHub Actions CI workflow (`.github/workflows/` is not present). Run `pre-commit run --all-files` and the CMake build and `ctest` commands above locally before opening a pull request.

## Guardrails

- Keep `runtime/` zero-dependency C++20 and warning-free (`songyan_asr` enforces `-Werror`).
- Do not bypass hooks (`--no-verify`) to make checks pass.
