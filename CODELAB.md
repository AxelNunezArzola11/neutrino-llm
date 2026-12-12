# Codelab: Porting and Running GGUF LLMs Natively on QNX 8.0 (Raspberry Pi 4B) with Deterministic 1 kHz Core Isolation

- **Live Interactive Version:** [https://axelnunezarzola11.github.io/neutrino-llm/](https://axelnunezarzola11.github.io/neutrino-llm/)
- **Difficulty:** Intermediate / Advanced (Embedded Systems & Real-Time OS)
- **Estimated Time:** 45 minutes
- **Target Hardware:** Raspberry Pi 4B (`BCM2711`, 4× Cortex-A72 **ARMv8.0-A**, 8 GB RAM)
- **Target OS:** QNX Neutrino 8.0 (`aarch64le`)
- **Upstream Reference:** [`ggml-org/llama.cpp`](https://github.com/ggml-org/llama.cpp)

---

## What You Will Build
In this hands-on codelab, you will:
1. Configure a Linux x86_64 host with **QNX SDP 8.0** for `aarch64le` cross-compilation.
2. Cross-compile `llama.cpp` for Raspberry Pi 4B's Cortex-A72 (`-O3 -march=armv8-a+crc+simd -DGGML_NATIVE=OFF`) and statically audit the binary with `ntoaarch64-objdump` to guarantee **0 disallowed ARMv8.2+/SVE opcodes**.
3. Wrap local GGUF inference (Gemma 2 2B `Q4_K_M`) inside a **native QNX Resource Manager** exposing `/dev/llm/gemma-json`, `/dev/llm/ctl`, and `/dev/llm/status` with GBNF grammar-constrained JSON output.
4. Enforce multi-core CPU isolation with `ThreadCtl(_NTO_TCTL_RUNMASK, ...)` and `SCHED_FIFO` (priority 50), then verify hard real-time 1 kHz determinism using `rt_watchdog`, `tracelogger`, and **QNX System Profiler**.

---

## Step 1: QNX SDP 8.0 Host Setup

### 1.1 Source the QNX SDP 8.0 Environment
On your Linux x86_64 host, source `qnxsdp-env.sh` and verify that `qcc`, `q++`, and `ntoaarch64-objdump` are on your `PATH`:

```bash
source ~/qnx800/qnxsdp-env.sh
which qcc q++ ntoaarch64-objdump
echo "QNX_HOST=$QNX_HOST"
echo "QNX_TARGET=$QNX_TARGET"
```

### 1.2 Clone NEUTRINO-LLM & Fetch Upstream `llama.cpp`
`neutrino-llm` is a standalone repository (not a fork). Fetch the pinned upstream `llama.cpp` source tree into `third_party/llama.cpp/`:

```bash
git clone https://github.com/AxelNunezArzola11/neutrino-llm.git
cd neutrino-llm
./scripts/fetch_upstream.sh
```

> **Why a patch instead of a fork?** Keeping QNX 8.0 adaptations in `patches/qnx-aarch64.patch` (handling `<limits.h>` vs `<sys/syslimits.h>`, QNX `ThreadCtl` affinity inside `ggml-cpu.c`, and disabling Linux-only `posix_spawn_file_actions_addchdir_np`) makes upgrades to newer `llama.cpp` releases transparent and auditable.

---

## Step 2: Cross-Compiling `llama.cpp` for Cortex-A72 (`-O3 + NEON`) & ISA Audit

### 2.1 The ARMv8.0-A Trap on Raspberry Pi 4B
The Raspberry Pi 4B's **Cortex-A72** implements **ARMv8.0-A** (`crc` + `simd`/NEON). It does **not** support ARMv8.2+ `sdot`/`udot`, ARMv8.6 `i8mm` (`smmla`/`ummla`), or SVE (`rdvl`/`addvl`). If CMake emits even a single `sdot` instruction, the QNX binary will crash with `SIGILL` on target.

### 2.2 Cross-Compile with `qcc`/`q++`
Run the reproducible build script, which applies `patches/qnx-aarch64.patch` idempotently and configures CMake with:
- `-DGGML_NATIVE=OFF`
- `-DCMAKE_C_FLAGS="-O3 -march=armv8-a+crc+simd"`
- `-DCMAKE_CXX_FLAGS="-O3 -march=armv8-a+crc+simd"`
- `-Wl,-z,stack-size=8388608` (QNX's default thread stack is smaller than Linux's 8 MB; `ggml` graph construction requires an explicit 8 MB stack).

```bash
./scripts/build_qnx.sh
```

### 2.3 Verify 0 Disallowed Opcodes with `ntoaarch64-objdump`
`build_qnx.sh` automatically audits every compiled ELF binary. You can also run the audit manually:

```bash
ntoaarch64-objdump -d build/neutrino-llm-resmgr \
  | grep -E '\b(sdot|udot|smmla|ummla|fmmla|bfmmla|rdvl|addvl)\b' | wc -l
```

**Expected Output:** `0` (`PASS: 0 disallowed ARMv8.2+/SVE opcodes`).

---

## Step 3: Wrapping LLM Inference in a Native QNX Resource Manager (`/dev/llm/*`)

Instead of exposing a TCP/IP HTTP server over `io-sock`, `src/resmgr/main.cpp` uses QNX's native **Resource Manager framework** (`dispatch_create()`, `resmgr_attach()`, `iofunc_func_init()`, `dispatch_block()`/`dispatch_handler()`) to expose **both** ported quantized GGUF models as standard POSIX device nodes (with automatic single-active-model eviction to preserve the 8 GB RAM budget):

- **`/dev/llm/nemotron` (`0666`):** **NVIDIA Nemotron-Mini-4B-Instruct (`Q4_K_M`)** for higher-capacity local reasoning.
- **`/dev/llm/gemma` & `/dev/llm/gemma-json` (`0666`):** **Google Gemma 2 2B-IT (`Q4_K_M`)** — `/dev/llm/gemma-json` enforces GBNF grammar-constrained JSON output for deterministic robotic action generation and faster edge latency (used in our 4-regime benchmark and live UVC + `libscreen` Vision HUD demo).
- **`/dev/llm/ctl` (`0600`):** Runtime control plane supporting `preload nemotron|gemma`, `evict`, `max_tokens=24`, and immediate `< 1 ms` `abort` (backed by an atomic job epoch + `ggml_abort_callback`).
- **`/dev/llm/status` (`0444`):** Instant, read-only JSON telemetry (`active_model`, `inference_state`, `tokens_per_sec`, `free_ram_mb`, `total_ram_mb`).

### Grammar-Constrained JSON (`src/resmgr/json_grammar.hpp`)
To prevent format hallucinations in safety-critical robotics, `/dev/llm/gemma-json` attaches `llama_sampler_init_grammar` with `kControlJsonGrammar`:

```ebnf
root   ::= "{" ws "\"action\":" ws action "," ws "\"speed\":" ws num "," ws "\"reason\":" ws str "}"
action ::= "\"STOP\"" | "\"SLOW\"" | "\"PROCEED\""
num    ::= ("0" | [1-9][0-9]*) ("." [0-9]{1,2})?
str    ::= "\"" [^"\\\n\r]{3,24} "\""
ws     ::= [ ]?
```

A brace-depth tracker (`JsonBraceTracker`) halts generation on the exact closing `}` token so no trailing prose is ever emitted.

### Smoke-Testing on the Raspberry Pi 4B
Copy `build/neutrino-llm-resmgr`, `build/rt_watchdog`, and your GGUF model (`gemma-2-2b-it-Q4_K_M.gguf`) to `/data/neutrino-llm/` on the Pi 4B:

```sh
cd /data/neutrino-llm
./neutrino-llm-resmgr --gemma /data/neutrino-llm/models/gemma-2-2b-it-Q4_K_M.gguf \
    --ctx 2048 --threads 2 --max-tokens 24 --runmask 0x07 &

echo "preload gemma" > /dev/llm/ctl
cat /dev/llm/status
echo "Scene: objects=1 max_area=0.40 cx=0.50. JSON:" > /dev/llm/gemma-json
cat /dev/llm/gemma-json
```

**Example Output:**
```json
{"action":"STOP","speed":0.0,"reason":"OBSTACLE AHEAD"}
```

---

## Step 4: Enforcing Runmask Core Isolation & Verifying Determinism

### 4.1 4-Core Deterministic Partition (`BCM2711`)
On Raspberry Pi 4B, USB and HDMI hardware IRQs default to Core 0. We therefore isolate our hard real-time safety loop on **Core 3 (`0x08`)**:
- **Core 3 (`0x08`):** `rt_watchdog` — 1 kHz `SCHED_FIFO` (priority 50) periodic timer (`TimerCreate` + `MsgReceivePulse`), publishing lock-free telemetry to `/dev/shmem/neutrino_rt_telemetry`.
- **Cores 0–2 (`0x07`):** `neutrino-llm-resmgr` (`ThreadCtl(_NTO_TCTL_RUNMASK, 0x07)`) and optional CPU/memory stress workers.
- **Core 1 (`0x02`):** `neutrino-vision-hud` (`libcamapi.so` UVC `640×480` + `libscreen.so` HUD).

### 4.2 Run the Live Real-Time Verification
```sh
./rt_watchdog --duration 30 --prio 50 --rt-runmask 0x08 --csv /dev/shmem/qnx_jitter.csv
```

Or launch the full interactive Vision + Telemetry HUD demo (with `[T]` live IPC vs. HTTP toggle, `[S]` stress toggle, and `[B]` benchmark report export):
```sh
./run_vision_demo.sh /data/neutrino-llm/models/gemma-2-2b-it-Q4_K_M.gguf 0x08 0x07
```

### 4.3 Capture a QNX Kernel Trace (`tracelogger` + QNX System Profiler)
While `neutrino-llm-resmgr` and `rt_watchdog` are running on the Pi 4B, capture a 5-second instrumented kernel trace:

```sh
tracelogger -n 0 -s 5 -f /tmp/neutrino_trace.kev
```

Copy `/tmp/neutrino_trace.kev` to your host and open it in **QNX Momentics IDE → System Profiler**:
1. Inspect the **CPU Timeline**: verify `rt_watchdog` executes exclusively on **CPU 3** with periodic 1 ms pulses and zero preemption by LLM threads.
2. Inspect **CPUs 0–2**: verify `neutrino-llm-resmgr` worker threads stay strictly inside `runmask 0x07`.
3. Compare against `neutrino_judge_benchmark_report.txt`: across **304,365 consecutive 1 kHz cycles**, Native QNX IPC achieved **0 deadline misses**, **1.62×–2.54× higher throughput**, and **15.0% fewer `> 50 µs` spikes** than HTTP (`io-sock`).

---

## Next Steps
- Explore `examples/rt_control_client.cpp` for a standalone C++ 1 kHz `SCHED_FIFO` control client.
- See `docs/CAMERA_QNX8_NOTES.md` for QNX 8.0 UVC camera ABI notes (`libcamapi.so.1`, `CAMERA_MODE_RO`, `ycbycr` format 14).
