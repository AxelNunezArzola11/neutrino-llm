summary: Deploy offline LLM inference natively on QNX 8.0 (Raspberry Pi 4) using libllama, a /dev/llm Resource Manager, and a 1 kHz real-time watchdog.
id: neutrino-llm-qnx8
categories: qnx8, ai, embedded
tags: intermediate
status: Published
authors: Axel N

# Neutrino-LLM: Native /dev/llm Inference & Real-Time Isolation on QNX 8.0

## Overview
Duration: 0:05:00

In this Codelab, you will cross-compile `llama.cpp` (`libllama`) for the Raspberry Pi 4 Model B (BCM2711 Cortex-A72, `aarch64le`, ARMv8.0-A NEON) on QNX Neutrino RTOS 8.0, expose GGUF `Q4_K_M` models natively as `/dev/llm/nemotron` and `/dev/llm/gemma` via a QNX Resource Manager, and verify `< 50 µs` mixed-criticality real-time latency at 1 kHz using `rt_watchdog`.

### Prerequisites
* QNX SDP 8.0 (`qcc` / `q++` toolchain) on a Linux host (`source <qnx800>/qnxsdp-env.sh`)
* Raspberry Pi 4 Model B (8 GB RAM) booted with `QNX 8.0.0 RaspberryPi4B aarch64le` and a `qnx6` partition for `> 2 GB` GGUF weights
* CMake >= 3.24 and `git`

Positive
: Unlike localhost HTTP servers (`llama-server`), `/dev/llm` uses QNX native fixed-priority message passing (`_NTO_CHF_FIXED_PRIORITY`), `strict_cpu=true` 1:1 processor-cluster pinning across Cores 1–3, and Single-Active-Model On-Demand memory management (`3,916 MB`–`4,925 MB` free of `8,128 MB`).

---

## Step 1: Day-1 Target Verification
Duration: 0:05:00

Run the Day-1 diagnostic script on your Raspberry Pi 4 QNX 8.0 target to confirm `8,128 MB` RAM visibility (`pidin info`), `qnx6` filesystem space (`df -h`), and baseline `apk` package behavior:

```sh
./scripts/day1_diag.sh
```

---

## Step 2: Fetch Pinned Upstream llama.cpp & Inspect QNX Patch
Duration: 0:05:00

Neutrino-LLM never forks `llama.cpp`. Fetch the pinned upstream tag `b12911` (`>= b12778`) and apply `patches/qnx-aarch64.patch`, which adapts four QNX 8.0 gaps under `#ifdef __QNX__` guards:

1. `ggml/cmake/common.cmake`: matches `aarch64.*` so QNX's `aarch64le` processor variable maps to `GGML_SYSTEM_ARCH=ARM`.
2. `ggml/src/ggml-feats.h`: replaces Linux `getauxval()` with `<sys/syspage.h>` (`SYSPAGE_ENTRY(cpuinfo)->flags & AARCH64_CPU_FLAG_SIMD`).
3. `ggml/src/ggml-cpu/ggml-cpu.c`: sets an **8 MB** `pthread_attr_setstacksize()` for `ggml` worker threads (avoiding QNX's 256 KB default thread stack overflow) and implements QNX 8.0 `_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT` cluster affinity in `ggml_thread_apply_affinity()`.
4. `ggml/src/ggml-cpu/ggml-cpu.cpp`: replaces `sysconf(_SC_PHYS_PAGES)` with `<sys/asinfo.h>` (`walk_asinfo("ram", ...)`).

```bash
./scripts/fetch_upstream.sh
```

---

## Step 3: One-Command ARMv8.0-A Build & Opcode Audit
Duration: 0:10:00

Ensure your QNX SDP 8.0 environment is active (`$QNX_HOST` and `$QNX_TARGET` set), then run the reproducible build script:

```bash
source ~/qnx800/qnxsdp-env.sh
./scripts/build_qnx.sh
```

`scripts/build_qnx.sh` applies `patches/qnx-aarch64.patch` idempotently, configures CMake for BCM2711 ARMv8.0-A (`-march=armv8-a`, `GGML_NATIVE=OFF`, `GGML_CPU_ALL_VARIANTS=OFF`, `GGML_CPU_KLEIDIAI=OFF`, `GGML_OPENMP=OFF`), builds `neutrino-llm-resmgr` and `rt_watchdog`, and audits `build/neutrino-llm-resmgr` with `ntoaarch64-objdump` to verify zero disallowed ARMv8.2+/SVE opcodes (`sdot`, `udot`, `smmla`, `ummla`, `fmmla`, `bfmmla`, `rdvl`, `addvl`).

---

## Step 4: Run /dev/llm & Benchmark 1 kHz Real-Time Jitter
Duration: 0:10:00

Deploy `build/neutrino-llm-resmgr` and `build/rt_watchdog` to the Raspberry Pi 4B target, pin inference across Cores 1–3 (`--runmask 0x0e`), and measure Core 0 RT jitter under continuous LLM saturation:

```sh
# Terminal 1 (QNX target): launch /dev/llm resource manager on Cores 1-3
./neutrino-llm-resmgr \
  --nemotron /data/models/nemotron-mini-4b-instruct-q4_k_m.gguf \
  --gemma /data/models/gemma-2-2b-it-q4_k_m.gguf \
  --ctx 2048 --threads 3 --runmask 0x0e

# Terminal 2 (QNX target): run 1 kHz SCHED_FIFO watchdog on Core 0
./rt_watchdog --duration 30 --prio 50 --runmask 0x01 --csv qnx_jitter_pinned.csv

# Terminal 3 (QNX target): cross-process echo -> cat on /dev/llm/nemotron
echo "Summarize QNX message passing in one sentence." > /dev/llm/nemotron
cat /dev/llm/nemotron

# Switch dynamically to Gemma 2 2B (evicts Nemotron automatically to save RAM)
echo "Explain deterministic scheduling in real-time operating systems." > /dev/llm/gemma
cat /dev/llm/gemma
```

---

## Step 5: Verified Raspberry Pi 4B Hardware Results
Duration: 0:05:00

On physical Raspberry Pi 4B hardware (`QNX 8.0.0 RaspberryPi4B aarch64le`, `8,128 MB` total RAM), running `rt_watchdog` on isolated Core 0 (`--runmask 0x01`) while Cores 1–3 executed continuous LLM inference (`--threads 3 --runmask 0x0e`, `strict_cpu=true`) produced:

* **`rt_watchdog` (30,000 samples @ 1 kHz, `SCHED_FIFO prio=50`, raw CSV in `docs/benchmarks/qnx_jitter_pinned.csv`):**
  * Violations `> 50 µs`: **`0`** (`0.00%`)
  * `min`: `0.00 µs` | `p50`: `0.80 µs` | `p99`: `10.56 µs` | `p99.9`: `11.41 µs` | **`max`: `19.78 µs`** (`Status: PASS`, target `< 50.0 µs`)
* **`neutrino-llm-resmgr` (`--ctx 2048`, `LLAMA_LOAD_MODE_NONE`):**
  * **NVIDIA Nemotron-Mini-4B-Instruct (`Q4_K_M`):** Graph reserve `349.96 ms` (`532.02 MiB` compute buffer), `3,916 MB` free RAM, zero `SIGILL` traps, clean cross-process `echo` -> `cat` streaming with `EOF`.
  * **Google Gemma 2 2B (`Q4_K_M`):** Dynamic model eviction (`Evicted active model 'nemotron' to preserve 8 GB RAM budget`), `4,925 MB` free RAM, fluent response over `/dev/llm/gemma`.
