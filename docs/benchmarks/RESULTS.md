# Neutrino-LLM Hardware Benchmark Results (Raspberry Pi 4B / QNX 8.0)

* **Target Hardware:** Raspberry Pi 4 Model B (8 GB LPDDR4, Broadcom BCM2711 Cortex-A72, ARMv8.0-A NEON)
* **Target OS:** `QNX 8.0.0 RaspberryPi4B aarch64le` (`8,128 MB` total RAM)
* **Upstream Base:** `llama.cpp` tag `b12911` + `patches/qnx-aarch64.patch` (compiled with `-march=armv8-a`, `GGML_NATIVE=OFF`, `GGML_CPU_ALL_VARIANTS=OFF`, `GGML_OPENMP=OFF`)
* **Raw Jitter Dataset:** [qnx_jitter_pinned.csv](qnx_jitter_pinned.csv) (`30,000` samples)

---

## 1. Mixed-Criticality 1 kHz Real-Time Jitter (`rt_watchdog`)

Measured with `rt_watchdog` (`1 kHz`, `SCHED_FIFO prio=50`, `TIMER_ABSTIME | TIMER_PRECISE`, `SIGEV_PULSE`, `mlockall(MCL_CURRENT | MCL_FUTURE)`, `ClockCycles()`, `10 ms` warmup, Core 0 isolated via `--runmask 0x01`) while `neutrino-llm-resmgr` ran continuous inference on **Cores 1–3** (`--threads 3 --runmask 0x0e`, `strict_cpu=true`):

| Metric | Measured Value | Target | Status |
| :--- | :--- | :--- | :--- |
| Samples recorded | `30,000` (`30 s` @ `1 kHz`) | `30,000` | PASS |
| Samples `> 50 µs` | `0` (`0.00%`) | `0` | PASS |
| Minimum jitter | `0.00 µs` | — | — |
| Median (`p50`) | `0.80 µs` | — | — |
| `p99` latency | `10.56 µs` | `< 50.0 µs` | PASS |
| `p99.9` latency | `11.41 µs` | `< 50.0 µs` | PASS |
| Maximum (`max`) | `19.78 µs` | `< 50.0 µs` | **PASS** |

Raw per-tick measurements are archived in [qnx_jitter_pinned.csv](qnx_jitter_pinned.csv).

---

## 2. `/dev/llm` Inference & Single-Active-Model Memory Validation

Executed on `neutrino-llm-resmgr` (`--ctx 2048 --threads 3 --runmask 0x0e`, `LLAMA_LOAD_MODE_NONE` / `--no-mmap`):

| Model (`Q4_K_M`) | Endpoint | Compute Buffer / Graph Reserve | Free RAM (of `8,128 MB`) | IPC & Lifecycle Verified |
| :--- | :--- | :--- | :--- | :--- |
| **NVIDIA Nemotron-Mini-4B-Instruct** | `/dev/llm/nemotron` | `532.02 MiB` (`349.96 ms` reserve) | `3,916 MB` free | Cross-process `echo` -> `cat` stream + clean `0`-byte `EOF`; zero `SIGILL` traps |
| **Google Gemma 2 2B** | `/dev/llm/gemma` | Dynamic reload after Nemotron eviction | `4,925 MB` free | `Evicted active model 'nemotron' to preserve 8 GB RAM budget` + fluent output over `/dev/llm/gemma` |

---

## 3. Static ISA Verification (`ntoaarch64-objdump`)

Disassembly audit of `build/neutrino-llm-resmgr` against BCM2711 Cortex-A72 (ARMv8.0-A) constraints:

* Disallowed ARMv8.2+/SVE instructions (`sdot`, `udot`, `smmla`, `ummla`, `fmmla`, `bfmmla`, `rdvl`, `addvl`): **0 occurrences (`PASS`)**.
