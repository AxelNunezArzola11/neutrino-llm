# NEUTRINO-LLM v3

**Native QNX Neutrino 8.0 Real-Time Local LLM Resource Manager & Visual Autonomy Subsystem**

[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)
[![Platform: QNX 8.0 aarch64le](https://img.shields.io/badge/QNX-Neutrino%208.0%20aarch64le-blue.svg)](https://www.qnx.com/)
[![Hardware: Raspberry Pi 4B](https://img.shields.io/badge/Hardware-Raspberry%20Pi%204B%20(Cortex--A72)-red.svg)](https://www.raspberrypi.com/)

> **Interactive Codelab (GitHub Pages):** **[https://axelnunezarzola11.github.io/neutrino-llm/](https://axelnunezarzola11.github.io/neutrino-llm/)**  
> **Hackathon Submission:** QNX Everywhere Hackathon — *Open-Source Contribution & Ports* + *Best Codelab/Tutorial* ([CODELAB.md](CODELAB.md)).  
> **Standalone Repository:** Clean, standalone QNX 8.0 project (not a fork). Upstream `llama.cpp` ([https://github.com/ggml-org/llama.cpp](https://github.com/ggml-org/llama.cpp)) is fetched at build time and adapted via a reproducible, minimal patch (`patches/qnx-aarch64.patch`).

---

## 1. Overview & Real-World Use Cases

**NEUTRINO-LLM v3** brings local, grammar-constrained Large Language Model (LLM) reasoning natively into the **QNX Neutrino 8.0** microkernel ecosystem—without HTTP servers, Docker containers, Python runtimes, or ROS 2 DDS overhead.

By wrapping a QNX 8.0-ported [`llama.cpp`](https://github.com/ggml-org/llama.cpp) inference engine inside a native **QNX Resource Manager** (`neutrino-llm-resmgr`), any C/C++ safety-critical process or shell script can invoke local GGUF models over standard POSIX file operations (`open`/`write`/`read`) backed by zero-copy microkernel `MsgSend`/`MsgReply` IPC, while a hard real-time **1 kHz `SCHED_FIFO` control loop** runs deterministically on an isolated CPU core on the same SoC.

### Multi-Model Support (POSIX Device Nodes)
`neutrino-llm-resmgr` ports `llama.cpp` natively to QNX 8.0 and supports **both** quantized GGUF models with dynamic single-active-model eviction to stay safely inside the Raspberry Pi 4B's 8 GB RAM budget:

- **NVIDIA Nemotron-Mini-4B-Instruct (`Q4_K_M`):** Exposed at `/dev/llm/nemotron` (and `/dev/llm/nemotron-json`).
- **Google Gemma 2 2B-IT (`Q4_K_M`):** Exposed at `/dev/llm/gemma` and `/dev/llm/gemma-json` (GBNF grammar-constrained JSON output for deterministic robotic action generation).

> **Benchmark & Vision HUD Model Choice:** The 4-regime hardware benchmark (`neutrino_judge_benchmark_report.txt`) and the live UVC + `libscreen` Vision HUD demo use **Gemma 2 2B `Q4_K_M` (`/dev/llm/gemma-json`)** for faster edge latency (**0.91 tok/s** nominal, **2.54×** higher throughput under stress vs. HTTP `io-sock`, and **304,365** consecutive 1 kHz cycles with **0** deadline misses).

### Where NEUTRINO-LLM Applies
- **Safety-Critical Autonomous Robotics:** Local tactical decision-making (`{"action":"STOP"|"SLOW"|"PROCEED","speed":...,"reason":"..."}`) coexisting with 1 kHz motor/PID control loops on a single embedded ARM SoC.
- **Software-Defined Vehicles (SDVs) & ADAS:** In-cabin/edge reasoning and structured command generation isolated from real-time CAN/safety watchdogs.
- **Industrial Automation & Cobots:** Offline, air-gapped anomaly interpretation and deterministic safety aborts (`< 1 ms` preemption via `/dev/llm/ctl`) with zero cloud dependency.
- **Medical Edge Devices:** Privacy-preserving, on-device clinical/sensor telemetry summarization under strict real-time scheduling guarantees.

---

## 2. System Architecture

NEUTRINO-LLM v3 enforces a strict **4-core deterministic partition** on the Raspberry Pi 4B (`BCM2711`, 4× Cortex-A72 ARMv8.0-A, 8 GB RAM) using `ThreadCtl(_NTO_TCTL_RUNMASK, ...)` and `SCHED_FIFO` (priority 50):

```mermaid
flowchart LR
    subgraph C3["Core 3 (runmask=0x08) — Hard Real-Time Safety Core"]
        RT["rt_watchdog (1 kHz, SCHED_FIFO prio=50)\nTimerCreate + MsgReceivePulse\n0 Deadline Misses across 304,365 cycles"]
    end

    subgraph SHM["/dev/shmem/neutrino_rt_telemetry"]
        RING["ARMv8 Lock-Free SeqLock + 256-Sample Ring\n(Zero Mutex, Zero Syscall on Core 3)"]
    end

    subgraph C1["Core 1 (runmask=0x02) — Vision & QNX Screen HUD"]
        CAM["UVC 640x480 Camera\n(/dev/sensor/camera4, libcamapi.so)"]
        HUD["neutrino-vision-hud (libscreen.so)\nLive Video + BBoxes + Jitter Scope\nHotkeys: [T] IPC/HTTP | [S] Stress | [B] Report | [Q] Quit"]
        CLI["Async Client Thread\n(Event-Triggered + Periodic)"]
    end

    subgraph C02["Cores 0–2 (runmask=0x07) — Cognitive Inference & Stress"]
        RESMGR["neutrino-llm-resmgr (QNX Resource Manager)\nresmgr_attach() + iofunc_*\n/dev/llm/gemma-json (GBNF)\n/dev/llm/ctl | /dev/llm/status\nGemma 2 2B Q4_K_M"]
        HTTP["llama-server (HTTP Baseline)\n127.0.0.1:8080 over io-sock"]
        STRESS["CPU + Memory-Bandwidth Stress Workers\n(Pinned strictly to 0x07, never Core 3)"]
    end

    RT -->|"1 kHz Atomic Write"| RING
    RING -->|"30 Hz Lock-Free Read"| HUD
    CAM -->|"YUY2 / MJPEG"| HUD
    HUD -->|"Scene Hazard"| CLI
    CLI -->|"Native MsgSend / MsgReply"| RESMGR
    CLI -->|"TCP/IP Loopback (io-sock)"| HTTP
    RESMGR -->|"Strict JSON Action"| HUD
    HTTP -->|"Strict JSON Action"| HUD
```

### Core Components
1. **Native QNX Resource Manager (`src/resmgr/main.cpp`):**
   - Uses `resmgr_attach()` and `iofunc_*` to mount `/dev/llm/gemma-json`, `/dev/llm/nemotron-json`, `/dev/llm/gemma`, `/dev/llm/nemotron`, `/dev/llm/ctl` (runtime `preload`, `evict`, `max_tokens=<n>`, and `< 1 ms` deterministic `abort`), and `/dev/llm/status` (live JSON telemetry including `tokens_per_sec` and QNX `free_ram_mb`).
   - Enforces GBNF grammar-constrained JSON (`src/resmgr/json_grammar.hpp`, `kControlJsonGrammar`) with a root-object brace-depth terminator so every response is guaranteed valid JSON (`{"action":"STOP"|"SLOW"|"PROCEED","speed":...,"reason":"..."}`) with zero markdown or prose hallucinations.
2. **Real-Time Watchdog & Lock-Free Telemetry (`src/watchdog/rt_watchdog.cpp`, `include/rt_telemetry_shm.hpp`):**
   - Runs at **1 kHz (`1,000 µs` period)** on **Core 3 (`0x08`)** at `SCHED_FIFO` priority 50 using `ChannelCreate(_NTO_CHF_FIXED_PRIORITY)` + `TimerCreate` + `MsgReceivePulse`.
   - Publishes per-tick jitter to `/dev/shmem/neutrino_rt_telemetry` via an ARMv8-safe cache-line-separated (`alignas(64)`) SeqLock + atomic ring buffer—zero mutexes, zero syscalls in the hot loop.
3. **Closed-Loop Vision & Telemetry HUD (`examples/neutrino_vision_hud.cpp`):**
   - Pinned to **Core 1 (`0x02`)**, captures live UVC `640×480` frames via `libcamapi.so`, runs a zero-dependency C++ motion/proximity hazard detector, renders the live video + bounding boxes + 1 kHz jitter oscilloscope onto native **QNX Screen (`libscreen.so`)**, and lets judges press **`[T]`** to toggle live between Native IPC and HTTP (`io-sock`), **`[S]`** to toggle CPU/memory stress, and **`[B]`** to export the benchmark report.

---

## 3. Why Native QNX IPC Beats HTTP (`io-sock`) LLMs

Traditional local LLM deployments (`ollama`, `llama-server`) expose a TCP/IP HTTP REST API over `127.0.0.1:8080`. On a real-time microkernel, routing local AI inference through a full networking stack (`io-sock`) introduces avoidable overhead and nondeterminism:

| Dimension | Native QNX IPC (`/dev/llm/gemma-json`) | HTTP/REST (`llama-server` over `io-sock`) |
| :--- | :--- | :--- |
| **Transport Mechanism** | Direct microkernel `MsgSend`/`MsgReply` | TCP/IP loopback (`io-sock`), socket buffers, HTTP framing |
| **Network Interrupts** | **Zero** socket/TCP interrupts | `io-sock` worker threads & loopback packet processing |
| **CPU Core Isolation** | Native `ThreadCtl(_NTO_TCTL_RUNMASK)` inside daemon | Unpinned server + `io-sock` threads contend across cores |
| **Under CPU/MEM Stress** | **0.71 tok/s** (2.54× faster than HTTP) | Collapses to **0.28 tok/s** (`60.5 s` RTT) |
| **Safety Abort** | `< 1 ms` atomic epoch + `ggml_abort_callback` via `/dev/llm/ctl` | Requires closing TCP socket / waiting on HTTP handler |

---

## 4. Verified Hardware Benchmarks (Raspberry Pi 4B, QNX 8.0)

All measurements below were captured directly on physical **Raspberry Pi 4B (`BCM2711`, 4× Cortex-A72, 8,128 MB RAM)** hardware running **QNX Neutrino 8.0 (`aarch64le`)** with **Gemma 2 2B (`Q4_K_M`)**, live UVC `640×480` camera + QNX Screen HUD on Core 1 (`0x02`), and a **1 kHz `SCHED_FIFO` (prio 50)** safety loop on Core 3 (`0x08`).

Full raw report: **[neutrino_judge_benchmark_report.txt](neutrino_judge_benchmark_report.txt)**.

| Regime | Samples (`N`) | Avg Jitter (`µs`) | P99 Jitter (`µs`) | Max Jitter (`µs`) | Spikes `> 50 µs` (%) | LLM Avg RTT (`ms`) | Throughput (`tok/s`) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Native IPC (`/dev/llm/gemma-json`) — Nominal** | 106,185 | **10.34** | **57.46** | 909.52 | **2.20%** | **22,542.2** | **0.91** |
| **Native IPC (`/dev/llm/gemma-json`) — Under CPU/MEM Stress** | 106,500 | **19.43** | **101.53** | **299.11** | **8.29%** | **36,250.8** | **0.71** |
| HTTP TCP/IP (`io-sock 127.0.0.1:8080`) — Nominal | 46,446 | 11.99 | 60.21 | 172.67 | 2.58% | 34,765.6 | 0.56 |
| HTTP TCP/IP (`io-sock 127.0.0.1:8080`) — Under CPU/MEM Stress | 45,234 | 21.39 | 113.66 | 313.72 | 10.74% | 60,510.8 | 0.28 |

### Key Takeaways
- **Zero Deadline Misses:** **304,365 consecutive 1 kHz cycles** across all 4 regimes with **0 deadline misses** (`Max < 1,000 µs` everywhere).
- **Nominal Regime:** Native QNX IPC delivers **1.62× higher throughput** (`0.91` vs `0.56 tok/s`), **12.2 s lower RTT** (`22.5 s` vs `34.8 s`), **10.34 µs** average jitter, and **15.0% fewer `> 50 µs` spikes** (`2.20%` vs `2.58%`).
- **Under Heavy CPU/Memory Stress:** Native QNX IPC delivers **2.54× higher throughput** (`0.71` vs `0.28 tok/s`), **24.3 s lower RTT** (`36.2 s` vs `60.5 s`), and strictly lower **Avg (`19.43` vs `21.39 µs`)**, **P99 (`101.53` vs `113.66 µs`)**, and **Max (`299.11` vs `313.72 µs`)** jitter.

---

## 5. QNX Kernel Trace Evidence

![QNX System Profiler Kernel Trace](docs/qnx_system_profiler_trace.png)

Captured on the Raspberry Pi 4B with `tracelogger -n 0 -s 5 -f /tmp/neutrino_trace.kev` and analyzed in **QNX Momentics IDE → System Profiler**:
- **CPU 3 (`rt_watchdog`):** Executes deterministic, periodic 1 kHz `SCHED_FIFO` (prio 50) wakeups with zero interference from LLM worker threads.
- **CPUs 0–2 (`neutrino-llm-resmgr`):** Runs quantized `ggml` matrix multiplications and serves `MsgSend`/`MsgReply` requests cleanly within its `0x07` runmask boundary.

---

## 6. Design Trade-offs, Fault Isolation & Scope

- **System 1 vs. System 2 (Real-Time Control ≠ LLM Latency):** NEUTRINO-LLM explicitly separates **System 1** hard real-time determinism (`1 kHz` / `< 1 ms` periodic control on Core 3) from **System 2** cognitive LLM inference (`22.5 s` nominal RTT on Cores 0–2). The engineering goal is **mixed-criticality hardware consolidation** on a single SoC—proving that heavy local AI inference never violates 1 kHz real-time bounds—not running an LLM at 1 kHz.
- **Concrete Use Case & Value:** Enables single-SoC consolidation for autonomous robotics and software-defined vehicles (SDVs), replacing a two-board architecture (dedicated RTOS/MCU + separate Linux AI computer) with one QNX Neutrino 8.0 SoC executing deterministic control alongside offline, GBNF-constrained JSON reasoning.
- **Microkernel Fault Isolation:** `neutrino-llm-resmgr` runs as an isolated user-space process communicating asynchronously over POSIX IPC. If the LLM stalls, takes 60+ seconds, or crashes, the QNX microkernel contains the fault and `rt_watchdog` on Core 3 continues executing at 1 kHz uninterrupted with safe local defaults.
- **Target Portability:** Validated on the QNX Everywhere reference hardware (Raspberry Pi 4B / `BCM2711`), the CMake build enforces strict baseline **ARMv8.0-A** flags (`-march=armv8-a+crc+simd`, statically verified with `0` disallowed ARMv8.2+/SVE opcodes via `ntoaarch64-objdump`), making it directly portable to other QNX 8.0 `aarch64le` targets (such as NXP i.MX8 and TI TDA4).
- **Scope & Safety Disclaimer:** NEUTRINO-LLM is an MIT-licensed open-source port and mixed-criticality reference architecture for QNX Neutrino 8.0. It is **not** a SIL/ASIL-certified safety product and should not be conflated with QNX OS for Safety.

---

## 7. Build, ISA Audit & Run Instructions

### Prerequisites
- **Host:** Linux x86_64 with **QNX SDP 8.0** (`source ~/qnx800/qnxsdp-env.sh`, providing `qcc`, `q++`, `ntoaarch64-objdump`) and CMake >= 3.20.
- **Target:** Raspberry Pi 4B (`BCM2711`, Cortex-A72 **ARMv8.0-A**, 8 GB RAM) running **QNX Neutrino 8.0 (`aarch64le`)**.
- **Upstream `llama.cpp`:** Fetched cleanly from [https://github.com/ggml-org/llama.cpp](https://github.com/ggml-org/llama.cpp) (not forked) via `./scripts/fetch_upstream.sh` and patched automatically with `patches/qnx-aarch64.patch`.

### One-Command Cross-Compile & ISA Audit
```bash
# 1. Source QNX SDP 8.0 environment
source ~/qnx800/qnxsdp-env.sh

# 2. Fetch pinned upstream llama.cpp (first time only)
./scripts/fetch_upstream.sh

# 3. Cross-compile all QNX 8.0 binaries (-O3 -march=armv8-a+crc+simd -DGGML_NATIVE=OFF)
#    and run the automated ntoaarch64-objdump ISA audit
./scripts/build_qnx.sh
```

`scripts/build_qnx.sh` automatically audits every compiled binary with `ntoaarch64-objdump` to guarantee **zero ARMv8.2+/SVE opcodes** (`sdot`, `udot`, `smmla`, `ummla`, `fmmla`, `bfmmla`, `rdvl`, `addvl`) that would trigger `SIGILL` on Raspberry Pi 4B's ARMv8.0-A Cortex-A72:
```text
[build_qnx] PASS: 0 disallowed ARMv8.2+/SVE opcodes in neutrino-llm-resmgr.
[build_qnx] PASS: 0 disallowed ARMv8.2+/SVE opcodes in rt_watchdog.
[build_qnx] PASS: 0 disallowed ARMv8.2+/SVE opcodes in neutrino-vision-hud.
```

### Running on the Raspberry Pi 4B (QNX 8.0)
Deploy the compiled binaries from `build/` and `scripts/run_vision_demo.sh` to `/data/neutrino-llm/` on the Pi 4B, along with a GGUF model (e.g., `gemma-2-2b-it-Q4_K_M.gguf`):

```sh
cd /data/neutrino-llm
./run_vision_demo.sh /data/neutrino-llm/models/gemma-2-2b-it-Q4_K_M.gguf 0x08 0x07
```

**Interactive Demo Controls:**
- `[T]` — Live toggle between **Native IPC (`/dev/llm/gemma-json`)** and **HTTP (`io-sock 127.0.0.1:8080`)**
- `[S]` — Toggle **CPU + Memory-Bandwidth Stress** on Cores 0–2 (`0x07`)
- `[B]` — Export 4-regime benchmark report to `/data/neutrino-llm/neutrino_judge_benchmark_report.txt`
- `[Q]` — Clean exit (auto-exports benchmark report and stops all daemons)

---

## 8. Tutorial & Documentation
- **Live Interactive Codelab (GitHub Pages):** **[https://axelnunezarzola11.github.io/neutrino-llm/](https://axelnunezarzola11.github.io/neutrino-llm/)**
- **[CODELAB.md](CODELAB.md):** Markdown version of the step-by-step QNX Codelabs tutorial (*Porting and Running GGUF LLMs Natively on QNX 8.0 with Deterministic 1 kHz Core Isolation*).
- **[docs/CAMERA_QNX8_NOTES.md](docs/CAMERA_QNX8_NOTES.md):** QNX 8.0 UVC camera ABI findings (`libcamapi.so.1`, `CAMERA_MODE_RO`, `ycbycr` format 14) and `tracelogger` workflow.
- **[neutrino_judge_benchmark_report.txt](neutrino_judge_benchmark_report.txt):** Raw 4-regime hardware benchmark report from the Raspberry Pi 4B.

## License
Released under the [MIT License](LICENSE). Copyright (c) 2026 Axel Nuñez Arzola.
