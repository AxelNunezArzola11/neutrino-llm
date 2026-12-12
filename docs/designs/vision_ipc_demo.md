# Neutrino-LLM v3: Closed-Loop Visual Autonomy & Real-Time Telemetry HUD

- **Status:** Reviewed & Finalized (Phase 2 — Post-Goldfish Audit)
- **Target Hardware:** Raspberry Pi 4B (`BCM2711`, 4x Cortex-A72 ARMv8.0-A, 8,128 MB RAM) + USB Camera (`/dev/sensor/camera4`, `camera_unit=4`) + HDMI Display (QNX Screen)
- **Target OS:** QNX Neutrino 8.0.0 (`aarch64le`), `procnto-smp-instr`, `io-sock`, `screen`, `sensor`
- **Design Principle:** Zero ROS 2 DDS overhead, zero external repo forks, strict 4-core deterministic partitioning, ARMv8-safe lock-free RT telemetry, and `0` disallowed ARMv8.2+/SVE opcodes.

---

## 1. Executive Summary & System Architecture

This document specifies the **Closed-Loop Visual Autonomy & Real-Time Telemetry Demo** for **Neutrino-LLM**. It integrates a live USB camera feed (`/dev/sensor/camera4`), on-device **TensorFlow Lite** object/face detection (`libtensorflowlite_c.so`, with a zero-dependency C++ fallback), grammar-constrained local LLM reasoning (`/dev/llm/gemma-json`), and a native **QNX Screen (`libscreen`)** real-time telemetry HUD.

Judges can press **`[T]`** live during the demonstration (via SSH `stdin` or USB keyboard via `SCREEN_EVENT_KEYBOARD`) to toggle between:
1. **Architecture A — Native QNX Resource Manager IPC (`/dev/llm/gemma-json`):** Direct microkernel `MsgSend`/`MsgReply` message passing with strict CPU runmask isolation (`Cores 2–3`, `0x0c`) and GBNF grammar-constrained JSON output (`kControlJsonGrammar`).
2. **Architecture B — HTTP/REST over QNX `io-sock` (`127.0.0.1:8080`):** Standard `llama-server` serving `POST /v1/chat/completions` over TCP loopback.

Both servers remain resident simultaneously using **Gemma 2 2B (`Q4_K_M`)** (~1.7 GB each) and execute one warm-up inference at startup, enabling an instant (`< 100 ms`) live transport switch with zero model reload delay inside the 8 GB RAM budget.

### 1.1 Strict 4-Core Deterministic Partition (`BCM2711`) & IRQ Mitigation

```mermaid
flowchart LR
    subgraph C0["RT Core (default Core 0, --rt-runmask 0x01; switchable to 0x08)"]
        RT["rt_watchdog --duration 0 --shm\n1 kHz SCHED_FIFO prio=50\nTimerCreate + MsgReceivePulse\nO(1) min/max/violations"]
    end

    subgraph SHM["/dev/shmem/neutrino_rt_telemetry"]
        SUM["Cache Line 0 (alignas 64)\nSeqLock Summary\n(100 ms updates)"]
        RING["Cache Line 1+ (alignas 64)\n256-Sample Ring + ring_head\n(1 ms updates)"]
    end

    subgraph C1["Core 1 (runmask=0x02) — Decoupled Perception, HUD & Client"]
        CAM["30 Hz Capture & HUD Thread\nlibsensor (/dev/sensor/camera4)\nlibscreen (RGBA8888 + 8x8 font)\nComputes p50/p99 from ring"]
        TFL["Async 3-5 Hz Vision Thread\nTFLite C API (1 thread)\nSingle-Slot Latest-Frame Mailbox"]
        CLI["Async LLM Client Thread\nReused qnx_http_client helpers\n(IPC /dev/llm/gemma-json\nor HTTP 127.0.0.1:8080)"]
    end

    subgraph C23["Cores 2–3 (runmask=0x0c) — Cognitive Inference"]
        RESMGR["neutrino-llm-resmgr\n/dev/llm/gemma-json (GBNF)\n--threads 2 --runmask 0x0c"]
        HTTP["llama-server (Baseline)\n127.0.0.1:8080 (io-sock)\n-t 2 -c 2048 -n 32 --parallel 1"]
    end

    RT -->|"Atomic SeqLock + release fence"| SUM
    RT -->|"1 kHz ring_head release"| RING
    SUM -->|"Acquire fence read (30 Hz)"| CAM
    RING -->|"Independent ring_head acquire"| CAM
    CAM -->|"Latest Frame (drop if busy)"| TFL
    TFL -->|"Latest Detections"| CAM
    TFL -->|"Hazard Summary"| CLI
    CLI -->|"Native MsgSend (Mode A)"| RESMGR
    CLI -->|"TCP Loopback (Mode B)"| HTTP
    RESMGR -->|"JSON Action"| CAM
    HTTP -->|"JSON Action"| CAM
```

**BCM2711 USB/HDMI IRQ Mitigation (`P0-5`):**
On Raspberry Pi 4B (`GIC-400`), USB xHCI/UVC (`io-usb-otg`/`sensor`) and HDMI/VSync (`screen`) hardware IRQs default to Core 0 and preempt `SCHED_FIFO prio=50`. Phase 1 includes an explicit on-target `pidin irqs` + `tracelogger` check under live camera + Screen load. All demo scripts expose `--rt-runmask` (default `0x01` Core 0; switchable to `0x08` Core 3 if BCM2711 Core 0 hardware IRQs exceed `50 us`, shifting LLM threads accordingly).

### 1.2 8 GB RAM Budget (`8,128 MB` Total on Raspberry Pi 4B)

| Subsystem | Process / Resource | Estimated RAM | Notes |
| :--- | :--- | ---: | :--- |
| QNX 8.0 Base OS + `io-sock` + `screen` + `sensor` | Kernel & drivers | ~550 MB | Includes `procnto-smp-instr` and display buffers |
| Architecture A (`neutrino-llm-resmgr`) | Gemma 2 2B `Q4_K_M` (`n_ctx=2048`, `load_mode=NONE`) | ~1,950 MB | Weights (~1.63 GB) + KV cache & compute graph |
| Architecture B (`llama-server`) | Gemma 2 2B `Q4_K_M` (`-c 2048 --parallel 1`) | ~1,950 MB | Resident + warmed up for instant `< 100 ms` `[T]` toggle |
| Vision + HUD (`neutrino-vision-hud`) | TFLite MobileNet-SSD (~15 MB) + double-buffered 720p RGBA Screen buffers (~8 MB) | ~120 MB | Runs strictly on Core 1 (`0x02`) |
| Real-Time Loop (`rt_watchdog --duration 0 --shm`) | Locked pages (`mlockall(MCL_CURRENT \| MCL_FUTURE)`) + `/dev/shmem/neutrino_rt_telemetry` (~16 KB) | ~10 MB | Runs strictly on RT Core (`--rt-runmask`) |
| **Total Resident** | | **~4,580 MB** | **~3,548 MB free headroom** (`> 43%` safety margin) |

---

## 2. Phase 0 Spike: Cross-Compiling `libtensorflowlite_c.so` (No Forks)

Because upstream TensorFlow `v2.17.1` pulls `cpuinfo`, `abseil-cpp`, `ruy`, and `flatbuffers` (which can hit QNX `CMAKE_SYSTEM_NAME=QNX` header/OS-detection walls), cross-compiling `libtensorflowlite_c.so` is isolated as **Phase 0** before any HUD or camera code is written.

### 2.1 Toolchain & Build Script (`scripts/build_tflite_qnx.sh`)
Reuses the exact QNX SDP 8.0 toolchain generation pattern from `scripts/build_qnx.sh` (`${BUILD_DIR}/qnx-aarch64le.toolchain.cmake` or VS Code QNX toolchain) with strict ARMv8.0-A flags:

```bash
# 1. Shallow-clone pinned upstream TensorFlow into third_party/ (gitignored)
git clone --depth 1 --branch v2.17.1 https://github.com/tensorflow/tensorflow.git third_party/tensorflow

# 2. Configure & build libtensorflowlite_c.so for QNX 8.0 aarch64le (ARMv8.0-A)
source ~/qnx800/qnxsdp-env.sh
cmake -S third_party/tensorflow/tensorflow/lite/c \
      -B build-tflite \
      -DCMAKE_TOOLCHAIN_FILE="${QNX_TOOLCHAIN_FILE}" \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_FLAGS="-march=armv8-a -mtune=cortex-a72 -O3 -D_QNX_SOURCE" \
      -DCMAKE_CXX_FLAGS="-march=armv8-a -mtune=cortex-a72 -O3 -D_QNX_SOURCE" \
      -DCMAKE_SHARED_LINKER_FLAGS="-lm" \
      -DTFLITE_ENABLE_XNNPACK=OFF \
      -DTFLITE_ENABLE_RUY=OFF \
      -DTFLITE_ENABLE_GPU=OFF \
      -DTFLITE_ENABLE_MMAP=OFF \
      -DBUILD_SHARED_LIBS=ON

cmake --build build-tflite -j"$(nproc)" --target tensorflowlite_c

# 3. Verify 0 disallowed ARMv8.2+/SVE opcodes
ntoaarch64-objdump -d build-tflite/libtensorflowlite_c.so \
  | grep -E '\b(sdot|udot|smmla|ummla|fmmla|bfmmla|rdvl|addvl)\b' | wc -l
```

### 2.2 TFLite C API Build Contract & Fallback (`P0-3`, `P0-4`)
- **Compile/Link for `neutrino-vision-hud`:**
  - Include: `-I third_party/tensorflow` (`#include "tensorflow/lite/c/c_api.h"`)
  - Link: `-L build-tflite -ltensorflowlite_c -Wl,-rpath,/data/neutrino-llm/lib -lsensor -lscreen -lsocket -lm`
  - Threading: `TfLiteInterpreterOptionsSetNumThreads(opts, 1)` (strictly 1 thread on Core 1 to avoid context-switch thrashing).
- **Model Tensor Contract (`ssd_mobilenet_v1_quant.tflite`):**
  - Input `[0]`: `UINT8 [1, 300, 300, 3]` (RGB888).
  - Outputs: `[0]` boxes `FLOAT32 [1, N, 4]` (`[ymin, xmin, ymax, xmax]` normalized `0..1`), `[1]` classes `FLOAT32 [1, N]`, `[2]` scores `FLOAT32 [1, N]`, `[3]` count `FLOAT32 [1]`. Filter detections with `score >= 0.50f`.
- **Phase 0 Fallback Gate:** If upstream TensorFlow `v2.17.1` requires invasive patching of `abseil-cpp`/`cpuinfo` (violating the no-forks principle), `neutrino-vision-hud` compiles with `-DNEUTRINO_USE_TFLITE=0` and falls back to a zero-dependency C++ motion/color-blob hazard detector with the exact same `Detection` struct interface so Phases 1–4 are never blocked.

### 2.3 Target Deployment Layout (`/data/neutrino-llm/`)
```text
/data/neutrino-llm/
├── lib/
│   └── libtensorflowlite_c.so         # Cross-compiled ARMv8.0-A TFLite C API
├── models/
│   ├── gemma-2-2b-it-Q4_K_M.gguf      # Shared GGUF for both resmgr & llama-server
│   ├── ssd_mobilenet_v1_quant.tflite  # 300x300 INT8 MobileNet-SSD (~4.3 MB)
│   └── coco_labels.txt                # 90 COCO class labels
├── neutrino-llm-resmgr
├── llama-server
├── rt_watchdog
└── neutrino-vision-hud
```

---

## 3. Grammar-Constrained Gemma Endpoint (`/dev/llm/gemma-json`)

### 3.1 Extending `src/resmgr/main.cpp` (`P0-1`)
Register **`/dev/llm/gemma-json`** alongside `/dev/llm/gemma`, `/dev/llm/nemotron`, and `/dev/llm/nemotron-json`:
- `model_key = "gemma"` (shares resident Gemma 2 2B weights with `/dev/llm/gemma` — zero eviction/reload).
- `enforce_json = true` — directly reuses **`kControlJsonGrammar`** from `src/resmgr/json_grammar.hpp` and the verified root-object brace-depth terminator in `run_inference_job()`.
- **Output Schema (matches existing `kControlJsonGrammar`):**
  ```json
  {"action": "STOP"|"SLOW"|"PROCEED", "speed": <float>, "reason": "<string>"}
  ```

### 3.2 Dual-Server Launch & Startup Warm-Up (`P1-9`)
- **Architecture A (`neutrino-llm-resmgr`):**
  ```sh
  ./neutrino-llm-resmgr --gemma /data/neutrino-llm/models/gemma-2-2b-it-Q4_K_M.gguf \
      --ctx 2048 --threads 2 --max-tokens 32 --runmask 0x0c > /dev/shmem/resmgr.log 2>&1 &
  ```
- **Architecture B (`llama-server`):**
  ```sh
  ./llama-server -m /data/neutrino-llm/models/gemma-2-2b-it-Q4_K_M.gguf \
      --host 127.0.0.1 --port 8080 -t 2 -c 2048 -n 32 --parallel 1 > /dev/shmem/llama_server.log 2>&1 &
  ```
- **Startup Warm-Up:** `scripts/run_vision_demo.sh` waits for `preload gemma` (`"active_model":"gemma"`) and `qnx-http-client --health` (`HTTP 200 OK`), then sends **one warm-up inference** to both `/dev/llm/gemma-json` and `127.0.0.1:8080` before starting `rt_watchdog` and `neutrino-vision-hud`.

---

## 4. ARMv8-Safe Lock-Free Shared Memory Telemetry (`P0-2`, `P1-6`)

`rt_watchdog` is extended with **`--duration 0`** (continuous streaming mode, skipping unbounded `std::vector` pre-allocation) and **`--shm /neutrino_rt_telemetry`** (`shm_open(..., O_CREAT | O_RDWR, 0666)`, `ftruncate`, `mmap`, zero-init before writing `magic`/`version`, `shm_unlink` on clean exit).

### 4.1 Cache-Line-Separated C++ Struct Layout (`include/rt_telemetry_shm.hpp`)

```cpp
#pragma once
#include <atomic>
#include <cstdint>

namespace neutrino_llm {

constexpr const char * kRtTelemetryShmName = "/neutrino_rt_telemetry";
constexpr uint32_t kRtTelemetryMagic = 0x4E525431U; // "NRT1"
constexpr uint32_t kRtTelemetryVersion = 1U;
constexpr size_t kRtRingCapacity = 256U; // Last 256 ms of 1 kHz jitter samples

struct alignas(64) RtTelemetrySummary {
    uint32_t magic;
    uint32_t version;
    std::atomic<uint64_t> seq; // Even = stable, Odd = writer in progress

    // Atomic bit-cast payloads updated every 100 ms in O(1) by RT Core
    std::atomic<uint64_t> total_samples;
    std::atomic<uint64_t> violations_gt_50us;
    std::atomic<uint64_t> min_us_bits;
    std::atomic<uint64_t> max_us_bits;
    std::atomic<uint64_t> last_us_bits;
};

struct alignas(64) RtTelemetryRing {
    // Separate cache line from RtTelemetrySummary to prevent false sharing
    std::atomic<uint32_t> ring_head; // Monotonic write index (mod kRtRingCapacity)
    std::atomic<uint32_t> ring_us_bits[kRtRingCapacity]; // bit-cast float
};

struct RtTelemetryShm {
    RtTelemetrySummary summary;
    RtTelemetryRing    ring;
};

} // namespace neutrino_llm
```

### 4.2 ARMv8 Acquire/Release Protocol (Strictly O(1) on RT Core)
- **RT Core Writer (`rt_watchdog --duration 0 --shm`, `SCHED_FIFO prio=50`):**
  1. **Every 1 ms (1 kHz pulse):** Writes `ring_us_bits[head & 255].store(bits, memory_order_relaxed)`, then `ring_head.store(head + 1, memory_order_release)`. Updates running `min`, `max`, `violations_gt_50us` in registers (`O(1)`).
  2. **Every 100 ms:** Increments `seq` to odd (`memory_order_relaxed`), emits `std::atomic_thread_fence(std::memory_order_release)`, stores summary atomics (`memory_order_relaxed`), emits `std::atomic_thread_fence(std::memory_order_release)`, increments `seq` to even (`memory_order_release`).
  3. **No `p50`/`p99` sorting on Core 0** — Core 1 computes rolling `p50`/`p99` from its local copy of `ring_us_bits[]`.
- **Core 1 Reader (`neutrino-vision-hud`, `O_RDONLY`, 30 Hz):**
  1. **Summary SeqLock:** Reads `s1 = seq.load(memory_order_acquire)` (retries up to 4 times if odd), loads atomic summary fields (`memory_order_relaxed`), emits `std::atomic_thread_fence(std::memory_order_acquire)`, reads `s2 = seq.load(memory_order_relaxed)`. Accepts iff `s1 == s2`.
  2. **Ring Snapshot (independent of `seq`):** Reads `h = ring_head.load(memory_order_acquire)`, copies the 256 `ring_us_bits[]` entries (`memory_order_relaxed`) into a local `float[256]` array, plots the live oscilloscope, and computes rolling `p50`/`p99` locally on Core 1.

---

## 5. Decoupled Core 1 Pipeline, QNX APIs & Judge Controls

### 5.1 Three-Thread Architecture on Core 1 (`runmask=0x02`) (`P0-3`, `P0-4`)
At startup, `neutrino-vision-hud` pins the entire process to Core 1 (`0x02`) via `ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT, ...)`.

1. **Thread 1 — 30 Hz Capture & QNX Screen HUD Thread (Main Thread, Core 1):**
   - **Camera (`<sensor/sensor.h>`, `-lsensor`):** Opens `camera_unit=4` via `sensor_open_by_unit(4, &sensor_handle)`, configures resolution/format (e.g., `640x480` YUY2/NV12), registers `sensor_set_event_callback` (or pulls `sensor_buffer_t` frames), converts to `RGBA8888` for display, and publishes a downscaled `300x300` RGB888 copy into a **single-slot latest-frame mailbox** (overwriting if the vision thread is busy — never blocks).
   - **QNX Screen (`<screen/screen.h>`, `-lscreen`):**
     1. `screen_create_context(&ctx, SCREEN_APPLICATION_CONTEXT)`
     2. `screen_create_window(&win, ctx)`
     3. `screen_set_window_property_iv`: `SCREEN_PROPERTY_USAGE = SCREEN_USAGE_WRITE`, `SCREEN_PROPERTY_FORMAT = SCREEN_FORMAT_RGBA8888`, `SCREEN_PROPERTY_BUFFER_SIZE = {1280, 720}`
     4. `screen_create_window_buffers(win, 2)`
     5. Per frame: `screen_get_window_property_pv(win, SCREEN_PROPERTY_RENDER_BUFFERS, (void**)bufs)` -> `screen_get_buffer_property_pv(bufs[0], SCREEN_PROPERTY_POINTER, &ptr)` + `screen_get_buffer_property_iv(bufs[0], SCREEN_PROPERTY_STRIDE, &stride)` -> rasterize camera frame, bounding boxes, oscilloscope, and HUD text using an embedded **8×8 bitmap font + software pixel/rect plotter** (respecting `stride`, never assuming `width * 4`) -> `screen_post_window(win, bufs[0], 1, dirty_rect, 0)`.
     6. Teardown: `screen_destroy_window(win)` -> `screen_destroy_context(ctx)`.
2. **Thread 2 — Async 3–5 Hz Vision Worker Thread (Core 1):**
   - Wakes on the single-slot latest-frame mailbox, runs `TfLiteInterpreterInvoke()` (1 thread) or the C++ fallback detector, and publishes the latest `std::vector<Detection>` to the HUD and LLM client thread.
3. **Thread 3 — Async LLM Client Thread (Core 1) (`P1-7`):**
   - Reuses `check_http_health()`, `run_http_request()`, and `run_ipc_request()` from `benchmarks/qnx_http_vs_ipc/qnx_http_client.cpp` (extracted into a shared header `benchmarks/qnx_http_vs_ipc/llm_transport_client.hpp`), adding `SO_RCVTIMEO`/`SO_SNDTIMEO` (15 s) and `EBUSY` backoff/retry for `/dev/llm/gemma-json`.
   - Polls `/dev/llm/status` for live `tokens_per_sec` and `free_ram_mb`.

### 5.2 Judge Controls & Signal-Safe Terminal Cleanup (`P1-8`)
- **Dual Input Channels:**
  - SSH `stdin` (guarded by `isatty(STDIN_FILENO)`): saves original `struct termios` and `fcntl` flags, enables raw non-blocking mode (`~(ICANON | ECHO)` + `O_NONBLOCK`), and restores original `termios`/flags in both normal exit (`[Q]`) and `SIGINT`/`SIGTERM` handlers.
  - USB Keyboard via QNX Screen: non-blocking `screen_get_event(ctx, ev, 0)` handling `SCREEN_EVENT_KEYBOARD` for `T`/`t` and `Q`/`q`.
- **Hotkeys:**
  - **`[T]`:** Atomically toggles `TransportMode::NATIVE_IPC` (`/dev/llm/gemma-json`) <-> `TransportMode::HTTP_IOSOCK` (`127.0.0.1:8080`) and resets HUD rolling RTT/jitter counters.
  - **`[Q]`:** Sets `g_running = false`, stops camera, joins worker threads, destroys Screen window/context, restores `termios`, and exits `0`.

---

## 6. Phased Implementation & Verification Checklist

| Phase | Deliverable | Verification Gate |
| :--- | :--- | :--- |
| **Phase 0 (Spike)** | `scripts/build_tflite_qnx.sh` (`libtensorflowlite_c.so`) + on-target `libsensor` (`camera_unit=4`) header/probe check | `libtensorflowlite_c.so` builds for QNX 8.0 `aarch64le` with `0` disallowed ARMv8.2+/SVE opcodes (or triggers `-DNEUTRINO_USE_TFLITE=0` fallback); `libsensor` opens `/dev/sensor/camera4` cleanly. |
| **Phase 1** | `include/rt_telemetry_shm.hpp` + `rt_watchdog --duration 0 --shm` + BCM2711 IRQ check (`pidin irqs` / `tracelogger`) | `rt_watchdog --duration 0 --shm` streams live snapshots to `/dev/shmem/neutrino_rt_telemetry` with `0` violations `> 50 us`; confirms whether `--rt-runmask 0x01` or `0x08` is optimal under camera+Screen load. |
| **Phase 2** | `/dev/llm/gemma-json` in `src/resmgr/main.cpp` (reusing `kControlJsonGrammar`) | `echo "..." > /dev/llm/gemma-json && cat /dev/llm/gemma-json` returns valid single-line JSON (`STOP`\|`SLOW`\|`PROCEED`) stopping at `}` with `0` model evictions. |
| **Phase 3** | Extract shared `llm_transport_client.hpp` (`EBUSY` retry + socket timeouts) + `examples/neutrino_vision_hud.cpp` + `scripts/build_qnx.sh` target/ISA audit integration | `./scripts/build_qnx.sh` builds `neutrino-vision-hud` with `0` warnings/errors and `PASS: 0 disallowed ARMv8.2+/SVE opcodes`. |
| **Phase 4** | `scripts/run_vision_demo.sh` (dual-server launch + warm-up + live HDMI demo) | Live Pi 4B HDMI demo renders `/dev/sensor/camera4`, TFLite bounding boxes, Core 0 jitter oscilloscope, and instant `< 100 ms` `[T]` toggle between Native IPC and HTTP (`io-sock`). |
