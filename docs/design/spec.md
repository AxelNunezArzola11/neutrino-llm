# Neutrino-LLM Technical Specification

* **Version:** 1.0
* **Date:** 2026-12-01
* **Author:** Axel N
* **Target OS:** QNX Neutrino RTOS 8.0 (`aarch64le` primary, `x86_64` QEMU functional CI)
* **Primary Hardware:** Raspberry Pi 4 Model B (8 GB LPDDR4, Broadcom BCM2711 Cortex-A72, ARMv8.0-A NEON, no dotprod/i8mm/SVE)

---

## 1. Hackathon Track, Positioning & Non-Duplication

### 1.1 Submission Categories
* **Primary Category:** **Open-Source Contribution & Ports**
  * Clean, original repository created inside the submission window (no upstream fork of `llama.cpp`).
  * Automated upstream fetch (`scripts/fetch_upstream.sh`) pinning an immutable `llama.cpp` tag `>= b12778` plus minimal, upstreamable `a/`/`b/` patches (`patches/qnx-aarch64.patch`).
* **Bonus Prizes Targeted:**
  * **Best Use of QNX-Specific Technologies (\$3,500):** Native `/dev/llm` QNX Resource Manager (`_NTO_CHF_FIXED_PRIORITY`, `dispatch_create_channel`, `resmgr_attach`, `iofunc_notify`, `MsgReceive`/`MsgReply`, `slog2`), mixed-criticality `SCHED_FIFO` + `TIMER_PRECISE` + `ThreadCtl(_NTO_TCTL_RUNMASK)` isolation.
  * **Best Codelab / Tutorial (\$3,500):** Reproducible `claat`-formatted QNX Codelab (`codelab/neutrino-llm.md`, unique ID `neutrino-llm-qnx8`) documenting cross-compilation, `/dev/llm` IPC, and mixed-criticality RT benchmarking.

### 1.2 Differentiation vs. Existing QNX `llama.cpp` Artifacts
* QNX's `8.0.3/extra` repository and `qnx-ports/build-files` PR #353 (`b12778` tested on `x86_64` QEMU) target generic CLI/`llama-server` usage, and `qnx/codelabs` already publishes `running-llama-cpp-qnx`.
* **Neutrino-LLM** differentiates empirically and architecturally via:
  1. **Day-1 BCM2711 `aarch64le` Hardware Verification (`scripts/day1_diag.sh`):** Capturing RAM (`pidin info`), `qnx6` filesystem capacity, and testing `apk` `llama.cpp` on Cortex-A72 to record concrete limitations (`SIGILL`, 256 KB worker stacks, lack of native `/dev/llm` IPC).
  2. **Native QNX `/dev/llm` Resource Manager:** Replacing localhost HTTP (`llama-server` / `io-sock`) with POSIX pathname endpoints (`/dev/llm/nemotron`, `/dev/llm/gemma`) backed by fixed-priority QNX message passing and single-active-model memory lifecycle.
  3. **Mixed-Criticality `rt_watchdog` Proof:** Quantifying `< 50 µs` jitter at 1 kHz under 100% LLM CPU saturation on BCM2711 with an identical Linux baseline on the same hardware.

---

## 2. Repository & Build Architecture

### 2.1 Directory Layout
```text
Neutrino-LLM/
├── .vscode/                    # Preserved VS Code QNX Toolkit config (aarch64le / x86_64)
├── CMakeLists.txt              # Unified QNX CMake build (libllama + resmgr + rt_watchdog)
├── Neutrino-LLM.cpp            # Preserved VS Code template entrypoint
├── docs/design/
│   ├── concepts_brief.md
│   └── spec.md
├── scripts/
│   ├── day1_diag.sh            # RPi 4 target diagnostic & apk verification
│   └── fetch_upstream.sh       # Shallow-clones pinned llama.cpp tag & applies patches/
├── patches/
│   └── qnx-aarch64.patch       # Tested a/b git diff for syspage.h & 8 MB worker stacks
├── src/
│   ├── resmgr/main.cpp         # /dev/llm native QNX Resource Manager daemon
│   └── watchdog/rt_watchdog.cpp# 1 kHz SCHED_FIFO RT benchmark
├── codelab/
│   └── neutrino-llm.md         # claat-formatted QNX Codelab
└── third_party/llama.cpp/      # Gitignored upstream checkout (populated by fetch_upstream.sh)
```

### 2.2 VS Code QNX Toolkit Compatibility
* The existing `.vscode/tasks.json` and `/home/axelnez/.vscode/extensions/qnx.qnx-vscode-1.2.0/cmake-toolchains/aarch64le.cmake` define:
  * `CMAKE_SYSTEM_NAME = QNX`
  * `QNX_PROCESSOR = aarch64le`
  * `CMAKE_SYSTEM_PROCESSOR = aarch64le`
  * `CMAKE_C_COMPILER = qcc` (`-Vgcc_ntoaarch64le`), `CMAKE_CXX_COMPILER = q++` (`-Vgcc_ntoaarch64le`)
* `CMakeLists.txt` preserves the `Neutrino-LLM` target and `install(TARGETS ... DESTINATION nto/${QNX_PROCESSOR}/bin)` convention, while gating ARMv8.0-A flags on `QNX_PROCESSOR STREQUAL "aarch64le"` so both `aarch64le` and `x86_64` builds succeed cleanly.

---

## 3. Component 1: `libllama` `aarch64le` Port (`BCM2711` Cortex-A72)

### 3.1 CMake Configuration & ISA Constraints
BCM2711 implements **ARMv8.0-A + NEON/FP16-storage** only; it lacks ARMv8.2+ `dotprod` (`sdot`/`udot`), `i8mm` (`smmla`), `bf16`, and `SVE`. Because `GGML_CPU_ALL_VARIANTS` and `GGML_CPU_ARM_ARCH` are mutually exclusive in `ggml/src/CMakeLists.txt`, `CMakeLists.txt` enforces:
* `-DGGML_NATIVE=OFF`
* `-DGGML_CPU_ALL_VARIANTS=OFF`
* `-DGGML_CPU_KLEIDIAI=OFF`
* `-DGGML_CPU_ARM_ARCH=armv8-a`
* `-DGGML_OPENMP=OFF`
* `-DGGML_SYSTEM_ARCH=ARM` (when `QNX_PROCESSOR STREQUAL "aarch64le"`, preventing `aarch64le` vs `aarch64` detection mismatch)
* `LLAMA_BUILD_TESTS=OFF`, `LLAMA_BUILD_EXAMPLES=OFF`, `LLAMA_BUILD_SERVER=OFF`, `LLAMA_CURL=OFF`, `BUILD_SHARED_LIBS=OFF`

### 3.2 Upstream Source Patch (`patches/qnx-aarch64.patch`)
1. **CPU Feature Detection (`<sys/syspage.h>`):**
   * QNX 8.0 has no `getauxval()`, `AT_HWCAP`, or `AT_HWCAP2` in `<sys/auxv.h>`.
   * Inside existing `#if defined(__linux__)` / `#elif defined(__QNX__)` platform branches in `ggml-cpu`, include `<sys/syspage.h>` and `<aarch64/syspage.h>` and query `SYSPAGE_ENTRY(cpuinfo)->flags & AARCH64_CPU_FLAG_SIMD` (or report baseline ARMv8.0-A NEON without probing Linux `hwcap`).
2. **8 MB Worker Thread Stack (`pthread_attr_setstacksize`):**
   * Linker flags (`-Wl,-z,stack-size=8388608`) resize only the **main** thread (512 KB default on QNX); worker threads created via `pthread_create(..., NULL, ...)` default to **256 KB** on QNX 8.0 and `SIGSEGV` during deep graph/tokenizer calls.
   * Patch `ggml`'s thread creation helper under `#ifdef __QNX__` to initialize `pthread_attr_t` and call `pthread_attr_setstacksize(&attr, 8 * 1024 * 1024)` (8 MB).

### 3.3 Model & Opcode Verification Gate
* **Models:** NVIDIA Nemotron-Mini-4B-Instruct (`Q4_K_M`, ~2.5 GB) and Google Gemma (`Q4_K_M`, ~1.6–2.6 GB), loaded with `use_mmap = false` (`--no-mmap`) and `n_ctx = 2048`.
* **Static Opcode Check:** Run `ntoaarch64-objdump -d` against compiled `aarch64le` binaries/objects and assert zero occurrences of `sdot`, `udot`, `smmla`, `ummla`, `fmmla`, or SVE instructions.

---

## 4. Component 2: `/dev/llm` Native QNX Resource Manager (`src/resmgr/main.cpp`)

### 4.1 QNX Channel, Dispatch & Pathname Registration
* Compiled with `-D_QNX_SOURCE` and `-Wl,-z,stack-size=8388608`.
* Creates a fixed-priority channel via `ChannelCreate(_NTO_CHF_FIXED_PRIORITY)` and passes it to `dispatch_create_channel(-1, DISPATCH_FLAG_NOLOCK, chid)` (preventing priority inversion where high-priority clients boost LLM worker threads via `MsgSend` priority inheritance).
* Registers pathname mount points via `resmgr_attach()` (defaulting to `/dev/llm/nemotron` and `/dev/llm/gemma`, configurable via CLI flags `--nemotron <path.gguf>` / `--gemma <path.gguf>` / `--ctx <n>` / `--threads <n>`).
* Initializes `iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs)` with custom `io_open`, `io_write`, `io_read`, `io_notify` (`iofunc_notify`), `io_unblock`, and `io_close_ocb`.
* Emits structured runtime logs via `slog2f()` (when `<sys/slog2.h>` is registered) and console diagnostics.

### 4.2 Decoupled Worker & Single-Active-Model On-Demand Lifecycle
* **Decoupled Dispatch:** `resmgr` handlers (`io_write` to submit a prompt, `io_read` to stream generated UTF-8 tokens, `io_notify` for `select`/`poll`/`ionotify` readiness) never run `llama_decode()` on the dispatch thread. Prompts are queued to a dedicated serialized inference worker thread (pinned to Cores 1–3 via `ThreadCtl(_NTO_TCTL_RUNMASK, ...)` at low fixed priority).
* **Single-Active-Model On-Demand Residency:** Only one model is resident in RAM at any instant. Before loading a newly requested endpoint's GGUF model, the worker calls `llama_free(ctx)` and `llama_model_free(model)` on the previously active model, keeping peak RSS under **3.5 GB** on the 8 GB Raspberry Pi 4 (no swap on QNX).
* **Inference Defaults:** `use_mmap = false` (avoids SD card page-fault latency spikes), `n_ctx = 2048`, buffered UTF-8 multi-byte boundary emission, and clean cancellation on `io_unblock` (`Ctrl-C` / `SIGKILL`) or `io_close_ocb`.

---

## 5. Component 3: `rt_watchdog` Real-Time Benchmark (`src/watchdog/rt_watchdog.cpp`)

### 5.1 Real-Time Loop Design
* Compiled with `-D_QNX_SOURCE`.
* Locks all current and future pages with `mlockall(MCL_CURRENT | MCL_FUTURE)`.
* Elevates thread priority to `SCHED_FIFO` priority **50** via `pthread_setschedparam()` / `sched_setscheduler()`.
* Supports optional CPU affinity via `ThreadCtl(_NTO_TCTL_RUNMASK, ...)` (`--runmask 0x01` for Core 0 isolation vs `0x0F` shared-core baseline).
* Creates a private channel and `SIGEV_PULSE` event armed on a `CLOCK_MONOTONIC` timer via `TimerCreate(CLOCK_MONOTONIC, &ev)` and `TimerSettime(..., TIMER_ABSTIME | TIMER_PRECISE, &itime, NULL)` at **1 kHz** (`1,000,000 ns` period).
* Measures wakeup jitter on every tick using `ClockCycles()` converted to nanoseconds via `SYSPAGE_ENTRY(qtime)->cycles_per_sec` (zero syscall overhead in the hot loop).
* Optionally emits `TraceEvent(_NTO_TRACE_INSERTUSRSTREVENT, ...)` markers for `tracelogger` (`.kev`) analysis.

### 5.2 Pass/Fail Metrics & Linux Baseline
* Collects per-tick wakeup latency (`actual_ns - expected_ns`) over a configurable duration (default 30 seconds = 30,000 samples) and outputs `min`, `p50`, `p99`, `p99.9`, `max`, and count of samples `> 50 µs` in both human-readable summary and CSV format.
* **Acceptance Target:** `p99.9` and `max` jitter `< 50 µs` under 100% 3-core/4-core LLM saturation on QNX 8.0 (`bcm2711-rpi4`), compared side-by-side against an identical `1 kHz` `SCHED_FIFO` `TIMER_ABSTIME` `CLOCK_MONOTONIC` Linux baseline on the same Raspberry Pi 4.

---

## 6. Component 4: `claat`-Formatted QNX Codelab (`codelab/neutrino-llm.md`)

* Authored in `github.com/qnx/codelabs` `claat` markdown format with unique `id: neutrino-llm-qnx8` (distinct from `running-llama-cpp-qnx`), valid `tags` (`intermediate`), `status: [Published]`, and explicit `Duration:` step headers.
* Covers: (1) QNX 8.0 RPi 4 target verification, (2) cross-compiling `libllama` for ARMv8.0-A without `getauxval`, (3) running `/dev/llm` native resource manager, and (4) measuring mixed-criticality `< 50 µs` jitter with `rt_watchdog`.
