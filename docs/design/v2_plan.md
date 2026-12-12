# Neutrino-LLM v2.0 Phased Implementation Plan

* **Author:** Axel N
* **Date:** 2026-12-03
* **Target Hardware & OS:** Raspberry Pi 4 Model B (`BCM2711`, Cortex-A72 ARMv8.0-A NEON, `8,128 MB` LPDDR4, zero swap) running QNX Neutrino RTOS 8.0.0 (`aarch64le`)
* **Upstream Base:** `llama.cpp` tag `b12911` (`ggml 1.1.1`) + [patches/qnx-aarch64.patch](../../patches/qnx-aarch64.patch)

---

## 1. Verified v1.0 Baseline Context

The existing v1.0 build is verified on physical Raspberry Pi 4B hardware:

* **Static ISA Safety:** `ntoaarch64-objdump -d build/neutrino-llm-resmgr` confirms `0` disallowed ARMv8.2+/SVE instructions (`sdot`, `udot`, `smmla`, `ummla`, `fmmla`, `bfmmla`, `rdvl`, `addvl`).
* **Resource Manager (`neutrino-llm-resmgr`):** Mounts `/dev/llm/nemotron` and `/dev/llm/gemma` using `_NTO_CHF_FIXED_PRIORITY`, device-level prompt/response state (supporting `echo` -> `cat` across independent processes with `0`-byte `EOF`), Single-Active-Model dynamic eviction (`3,916 MB` free RAM with Nemotron-Mini-4B-Instruct `Q4_K_M`, `4,925 MB` free RAM with Gemma-2-2B-IT `Q4_K_M`), and QNX 8.0 cluster-pinned `ggml_threadpool` (`--threads 3 --runmask 0x0e`, `strict_cpu=true`) across Cores 1–3.
* **Deterministic Jitter (`rt_watchdog`, 1 kHz, `SCHED_FIFO prio=50`, Core 0 `--runmask 0x01`, 30,000 samples under continuous 3-core LLM saturation):**
  * `Samples: 30000 | >50 us: 0 | min: 0.00 us | p50: 0.80 us | p99: 10.56 us | p99.9: 11.41 us | max: 19.78 us`
  * `Status: PASS` ([docs/benchmarks/qnx_jitter_pinned.csv](../benchmarks/qnx_jitter_pinned.csv))

---

## 2. EGM Goldfish Review Synthesis & Resolved Blockers

Four parallel zero-context Goldfish reviewers (`egm-design`, `egm-codebase-details`, `egm-implementation-readiness`, `egm-inventive-catalyst`) audited the proposed v2.0 scope directly against [src/resmgr/main.cpp](../../src/resmgr/main.cpp), [src/watchdog/rt_watchdog.cpp](../../src/watchdog/rt_watchdog.cpp), `third_party/llama.cpp` (`b12911`), and the QNX SDP 8.0 sysroot.

| Reviewer | Lens | Status |
| :--- | :--- | :--- |
| `egm-design` | Hostile Design Critic | completed |
| `egm-codebase-details` | QNX & `llama.cpp` Codebase Auditor | completed |
| `egm-implementation-readiness` | Implementation Readiness (Zero-Decision) | completed |
| `egm-inventive-catalyst` | TRIZ Contradiction & Skeptical Architect | completed |

### 2.1 Nine Blockers Resolved Before Implementation

1. **`free_ram_mb` via `syspage`/`asinfo` is static boot RAM, not live free RAM (`egm-codebase-details`, `egm-design`):**
   * *Finding:* `walk_asinfo("ram", ...)` reads the static startup syspage table (~`8,128 MB`) and never changes when models load or evict.
   * *Resolution:* Query live free physical RAM via `<sys/mman.h>`: `posix_typed_mem_open("/memory/ram/sysram", O_RDONLY, POSIX_TYPED_MEM_ALLOCATE)` + `posix_typed_mem_get_info(fd, &info)` (`info.posix_tmi_length` for free bytes, `info.__posix_tmi_total` for total bytes), falling back to `stat("/proc", &st)` (`st.st_size`) if permission restricts `/memory/ram/sysram`.

2. **`ggml_abort_callback` cannot preempt compute in `< 1 ms` (`egm-codebase-details`, `egm-implementation-readiness`, `egm-inventive-catalyst`):**
   * *Finding:* In `ggml_graph_compute_thread()` (`ggml-cpu.c:3389-3393`), `cplan->abort_callback` is polled only after each finished graph node, never mid-kernel (`MUL_MAT` / `FLASH_ATTN_EXT` can run 5–50+ ms on Cortex-A72 during prefill `kBatchSize = 512`), and `llama_model_load_from_file()` never calls `abort_callback`.
   * *Resolution:* Adopt an honest two-tier abort model:
     * **Control-plane abort (`< 100 µs`):** `/dev/llm/ctl` sets an atomic job-epoch (`abort_up_to_job_id`) and immediately unblocks waiting `/dev/llm/*` readers with `ECANCELED`.
     * **Compute-plane unwind (bounded node boundary):** Wire `cparams.abort_callback` / `llama_set_abort_callback()` AND `mparams.progress_callback` to the lock-free job-epoch check, reduce `cparams.n_ubatch = 64` (and prompt chunking `kBatchSize = 64`) to bound node duration, handle `llama_process() == 2` (`GGML_STATUS_ABORTED`) cleanly, and clear partial KV state via `llama_memory_clear()`.

3. **`io_notify_cb` TOCTOU lost wakeup & AB-BA deadlock (`egm-design`):**
   * *Finding:* `io_notify_cb` currently inspects `dev->out_ready` under `g_state.mu`, releases `g_state.mu`, and then acquires `iofunc_attr_lock(&dev->attr)`. A worker emission in that window loses `iofunc_notify_trigger`. Conversely, acquiring `dev->attr` inside `g_state.mu` triggers an AB-BA deadlock because QNX `iofunc_*_default` locks `dev->attr` before user callbacks.
   * *Resolution:* Enforce strict global lock order **`dev->attr` -> `g_state.mu`** everywhere (never acquire `dev->attr` while holding `g_state.mu`), and never invoke `MsgReply`/`MsgError` while holding any lock.

4. **GBNF sampler ordering `SIGABRT` & `active_alias` eviction thrashing (`egm-codebase-details`, `egm-design`, `egm-implementation-readiness`):**
   * *Finding:* Placing `llama_sampler_init_grammar` after `top_p` or `dist` can cause all surviving tokens to mask to `-INFINITY`, triggering `NaN` or an uncaught `std::runtime_error` (`llama-grammar.cpp:1857` -> `SIGABRT`). Also, keying `ensure_model_loaded()` on `dev->alias` causes a 2.5 GB SD eviction/reload whenever clients alternate between `/dev/llm/nemotron` and `/dev/llm/nemotron-json`.
   * *Resolution:* Put `llama_sampler_init_grammar` **first** in the sampler chain (`grammar -> temp -> top_p -> dist`), null-check initialization, wrap `llama_sampler_sample()` in `try/catch`, pass `special=false` to `llama_token_to_piece()`, cache the grammar sampler per model to avoid scanning 131K–256K vocab entries on every prompt (resetting with `llama_sampler_reset()`), and separate `model_key` from `device_alias` so both Nemotron endpoints share the resident GGUF in RAM.

5. **`/dev/llm/status` offset tearing & `/dev/llm/ctl` single-dispatch-thread stalls (`egm-design`, `egm-implementation-readiness`, `egm-codebase-details`):**
   * *Finding:* Current `io_read_cb` ignores `ocb->offset`, and `active_alias` / `max_tokens` lack synchronization. Executing `preload`/`evict` synchronously on the single dispatch thread would freeze `/dev/llm/status` and `abort` for 10–30 s; mounting `/dev/llm/ctl` `0666` allows unprivileged DoS.
   * *Resolution:* Freeze `/dev/llm/status` JSON snapshots per-OCB on `open` (or `offset == 0`) with `ocb->offset` tracking (`0444`, writes rejected with `EROFS`). Mount `/dev/llm/ctl` as `0600`, clamp `max_tokens` to `[1, n_ctx - 1]`, and dispatch `preload`/`evict` asynchronously through the worker job queue.

6. **Multi-client prompt corruption & vision cancellation livelock (`egm-design`):**
   * *Finding:* Device-global buffers in `LlmDevice` cause concurrent writers to concatenate or cancel each other's prompts; streaming 5–30 Hz vision updates into a 3–6 tok/s model causes continuous cancellation livelock.
   * *Resolution:* Enforce single-flight admission (`EBUSY` on `/dev/llm/nemotron-json` while active unless explicitly preempted via `/dev/llm/ctl abort`) and client-side change-detection + rate-limiting (`<= 0.5 Hz`) in the vision bridge.

7. **`tracelogger` SD DMA jitter & `procnto-smp-instr` dependency (`egm-design`, `egm-codebase-details`, `egm-implementation-readiness`):**
   * *Finding:* Direct-to-SD `tracelogger` emits MB/s of eMMC2 DMA IRQs on Core 0, and `tracelogger`/`TraceEvent` return `ENOSYS` unless booted with `procnto-smp-instr`.
   * *Resolution:* Probe `/usr/sbin/tracelogger` and instrumented kernel availability upfront; capture filtered (`-F`) ring traces into RAM (`/dev/shmem/neutrino.kev`, capped `<= 32 MB`) pinned off Core 0 at priority 20, copying to SD only after the test stops.

8. **`rt_control_client.cpp` `INHERIT_RUNMASK` trap & heap contention (`egm-design`, `egm-implementation-readiness`):**
   * *Finding:* Calling `ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT)` for Core 0 (`0x01`) *before* spawning the LLM I/O thread pins the I/O thread onto Core 0. Heap allocations (`std::string`) inside the RT thread also contend on `libc` allocator locks.
   * *Resolution:* Spawn the low-priority LLM I/O worker thread first (pinned to Core 1 `0x02`), pin the main RT thread to Core 0 (`0x01`) second, and exchange data via a pre-allocated cache-line-aligned atomic double-buffer (zero heap allocations or syscalls in the 1 kHz loop).

9. **Phase 5 QNX 8.0 sysroot gaps & `ggml` symbol collisions (`egm-codebase-details`, `egm-design`, `egm-inventive-catalyst`):**
   * *Finding:* OpenCV, `camera_api.h`, `sys/asoundlib.h`, `libasound.so`, and `libjpeg.so` do not exist in `/home/axelnez/qnx800/target/qnx/`. Linking `whisper.cpp` statically alongside `llama.cpp` causes duplicate `ggml_*` symbols. Furthermore, `whisper-tiny.en` (`n_state = 384`) is incompatible with `Q4_K` (`QK_K = 256`).
   * *Resolution:* Replace OpenCV with a zero-dependency C++ sensor/vision bridge (`libpng` / PPM / UDP telemetry frames). Isolate `whisper.cpp` in its own CMake build directory (`build-whisper/`) as a separate executable (`neutrino-stt-client`) using **`ggml-tiny.en-q5_0.bin`** (~31 MB weights, block size 32) or **`q8_0`** on 16 kHz mono WAV/PCM input, pinned to Cores 1–3 (`0x0e`) and audited with `ntoaarch64-objdump`.

### 2.2 TRIZ Contradictions Table

| Contradiction | TRIZ Resolution | Trade-off Accepted |
| :--- | :--- | :--- |
| `< 1 ms` safety abort vs. multi-ms `ggml` `MUL_MAT` nodes | **Extraction + Segmentation:** `< 100 µs` control-plane atomic epoch abort + segmented `n_ubatch=64` compute unwind | Slightly lower prompt-eval tok/s with smaller `n_ubatch` |
| Structured JSON endpoint vs. 2.5 GB reload thrashing | **Segmentation:** Shared `model_key` backing weights + per-endpoint `enforce_json` view | Switching views clears KV cache (already required per prompt) |
| Closed-loop RT+LLM demo vs. Core 0 blocking/heap locks | **Extraction + Inversion:** 2-thread split (Core 0 lock-free setpoint vs. Core 1 `/dev/llm` I/O + staleness safe-stop) | Up to 1 ms (`1` tick) handoff latency between threads |
| Kernel trace proof vs. SD-card DMA Core 0 jitter | **Preliminary Action:** RAM-only `/dev/shmem/neutrino.kev` (`<= 32 MB`) pinned to Core 1 prio 20; flush post-run | Trace window capped to ~3–5 seconds at high event rate |
| Multimodal STT+Vision vs. `4.5 GB` RAM cap & QNX minimalism | **Cheap Dispensables:** Drop OpenCV; run `whisper-tiny.en Q5_0` as an ephemeral external process + `libpng`/PPM bridge | Requires external WAV/PCM/PPM/telemetry inputs rather than V4L2/ALSA |

---

## 3. Alternatives Considered

* **Execute `preload`/`evict` synchronously inside `io_write_cb` on `/dev/llm/ctl`:** Rejected because `neutrino-llm-resmgr` uses a single dispatch loop; synchronous 10–30 s SD model loads freeze `/dev/llm/status` and block `abort`.
* **Mount `/dev/llm/nemotron-json` with a separate `active_alias`:** Rejected because `ensure_model_loaded()` would evict and reload the 2.5 GB Nemotron GGUF on every switch between text and JSON endpoints.
* **Benchmark QNX `/dev/llm` solely against stock Linux + Ollama HTTP:** Rejected as apples-to-oranges (conflates Go GC, HTTP/JSON, `mmap`, and unpinned scheduling with kernel preemption); replaced with a 2×2 matrix including identical C++ `llama.cpp b12911` + `SCHED_FIFO` on Linux.
* **Cross-compile OpenCV and statically link `whisper.cpp` into `neutrino-llm-resmgr`:** Rejected due to absent V4L2/ALSA/OpenCV libraries in QNX SDP 8.0, `ggml 1.1.1` symbol collisions, and zero-swap `4.5 GB` RAM risk.

---

## 4. System-Wide Invariants & Peak RAM Budget

### 4.1 Lock Ordering & Real-Time Isolation Invariants
1. **Strict Lock Hierarchy:** `dev->attr` (`iofunc_attr_lock`) -> `g_state.mu` -> lock-free atomics (`current_job_id`, `abort_up_to_job_id`, `max_tokens`, telemetry counters). Never acquire `dev->attr` inside `g_state.mu`. Never call `MsgReply`, `MsgError`, `llama_process`, `llama_model_load_from_file`, or `ggml_threadpool_new` while holding any mutex.
2. **Core 0 Hard-RT Boundary:** Core 0 (`0x01`) is reserved exclusively for `SCHED_FIFO prio=50` real-time threads (`rt_watchdog` OR `rt_control_client` — never both simultaneously during jitter certification). All `neutrino-llm-resmgr` dispatch/worker threads, `tracelogger`, STT, and vision processes run pinned to Cores 1–3 (`0x0e` via QNX 8.0 single-CPU cluster pinning) at `SCHED_RR prio <= 10` (`tracelogger` prio 20).
3. **Thermal & Power Guard:** Log Raspberry Pi 4B SoC temperature before and after every benchmark run to detect `>= 80°C` throttling.

### 4.2 Peak RAM Budget (`8,128 MB` Installed, `<= 4,500 MB` Peak Ceiling, Zero Swap)

| Configuration / Phase | Active Resident Footprint | Total Used (Approx.) | Remaining Headroom | Under `4.5 GB` Cap? |
| :--- | :--- | :--- | :--- | :--- |
| QNX 8.0 Base OS + Services | `~350 MB` | `~350 MB` | `~7,778 MB` | Yes |
| **Phase 1:** `neutrino-llm-resmgr` + Nemotron-4B `Q4_K_M` (`n_ctx=2048`, `532 MiB` compute) | `~3,860 MB` | `~4,210 MB` (verified `3,916 MB` free) | `3,916 MB` | Yes (`4.11 GB`) |
| **Phase 2:** + `/dev/llm/nemotron-json` (shared weights + cached GBNF sampler) | `+20 MB` | `~4,230 MB` | `~3,898 MB` | Yes |
| **Phase 3:** + `rt_control_client` (`~8 MB`) + `/dev/shmem/neutrino.kev` (`32 MB` max) | `+40 MB` | `~4,270 MB` | `~3,858 MB` | Yes |
| **Phase 4:** Linux RPi OS comparative benchmark | Separate OS boot | N/A on QNX | N/A | N/A |
| **Phase 5 (with Gemma 2 2B):** + `whisper-tiny.en Q5_0` (`~180 MB` RSS) + `vision_bridge` (`~20 MB`) | `~3,200 MB` (Gemma) + `~200 MB` | `~3,400 MB` | `~4,728 MB` | Yes (`3.32 GB`) |
| **Phase 5 (with Nemotron-4B):** Ephemeral `whisper-tiny.en Q5_0` (exits before decode) + `vision_bridge` (`~20 MB`) | Serialized against LLM decode | `<= 4,290 MB` | `>= 3,838 MB` | Yes (gated by `>= 512 MB` free-RAM check) |

---

## 5. Detailed Phased Implementation Plan

### Phase 1 — Control & Telemetry Nodes (`/dev/llm/ctl`, `/dev/llm/status`) & Two-Tier Safety Abort

#### Target Scope & File Boundary
* Create: `src/resmgr/status_ctl.hpp` (JSON serializer, `/dev/llm/ctl` parser, live QNX RAM probe)
* Modify: `src/resmgr/main.cpp`, `CMakeLists.txt` (if adding header/source), `scripts/build_qnx.sh` (verify unchanged target list still builds/audits)

#### Actionable Specifications
1. **Live QNX Memory Query (`query_qnx_ram_mb`):**
   * Primary: `posix_typed_mem_open("/memory/ram/sysram", O_RDONLY, POSIX_TYPED_MEM_ALLOCATE)` + `posix_typed_mem_get_info(fd, &info)` -> `free_ram_mb = info.posix_tmi_length / (1024 * 1024)` and `total_ram_mb = info.__posix_tmi_total / (1024 * 1024)`.
   * Fallback (if `EACCES`/`ENOENT`): `stat("/proc", &st)` (`st.st_size` for free RAM) + `walk_asinfo("ram", ...)` for total RAM.
2. **Telemetry & Atomic State (`DaemonState`):**
   * Track `std::atomic<uint64_t> current_job_id{0}`, `std::atomic<uint64_t> abort_up_to_job_id{0}`, `std::atomic<uint64_t> total_requests{0}`, `std::atomic<uint64_t> aborted_requests{0}`, `std::atomic<int32_t> max_tokens{256}`, `std::atomic<int> inference_state` (`0=idle, 1=loading, 2=prefill, 3=decoding, 4=evicting`), and `double last_tokens_per_sec` (guarded by `g_state.mu`).
   * Keep `std::string active_model_key` synchronized under `g_state.mu` whenever `ensure_model_loaded` / `unload_active_model` updates it.
3. **`/dev/llm/status` Endpoint (`S_IFCHR | 0444`):**
   * Reject `open(..., O_WRONLY | O_RDWR)` and `io_write_cb` with `EROFS` (or `EACCES`).
   * On `io_open_cb` (or first `io_read_cb` with `ocb->offset == 0`), freeze a per-OCB JSON snapshot in an OCB-keyed map (cleaned in `io_close_ocb_cb`):
     ```json
     {"active_model":"nemotron","inference_state":"idle","tokens_per_sec":3.42,"free_ram_mb":3916,"total_ram_mb":8128,"worker_runmask":"0x0e","max_tokens":256,"n_ctx":2048,"queue_depth":0,"total_requests":4,"aborted_requests":0}
     ```
     (trailing `\n`; `active_model` is `null` when unloaded).
   * Serve slices using `ocb->offset`, advancing `ocb->offset += to_send` and returning `0`-byte `EOF` once `ocb->offset >= snapshot.size()`. Ensure `rattr.msg_max_size = 4096`.
4. **`/dev/llm/ctl` Endpoint (`S_IFCHR | 0600`):**
   * Reject `io_read_cb` with `0`-byte `EOF` (write-only control node). Enforce `kMaxCtlBytes = 256`; trim trailing `\r\n` and whitespace.
   * **Command Grammar & `errno` Table:**
     * `abort` -> Sets `abort_up_to_job_id.store(current_job_id.load())`, wakes blocked readers with `ECANCELED` (or flushes pending output + EOF per job), clears any queued unstarted inference jobs for the active device, returns `EOK` in `< 100 µs`. (No-op when `current_job_id == 0` / idle so it never latches onto the next prompt.)
     * `preload nemotron` | `preload gemma` -> Validates alias exists and `model_path` is non-empty (`ENOENT` if unknown alias, `ENODEV` if `--<alias>` path unset), queues async `WorkerCommand{PRELOAD, dev}` onto `job_queue`, returns `EOK`.
     * `evict` -> Queues async `WorkerCommand{EVICT, nullptr}` onto `job_queue` (if inference is active, cancels current job first and evicts), returns `EOK`.
     * `max_tokens=<n>` -> Parses base-10 integer; returns `EINVAL` if non-numeric or `ERANGE` if `< 1` or `>= n_ctx`; otherwise stores atomically to `g_state.max_tokens` and returns `EOK`.
     * Any unrecognized command -> returns `EINVAL`.
5. **Two-Tier Abort Hooks (`ggml_abort_callback` & `progress_callback`):**
   * Set `cparams.n_ubatch = 64` and `kBatchSize = 64` so prefill nodes complete within bounded ms.
   * Pass `cparams.abort_callback = &qnx_abort_cb` (checks `g_state.stop.load() || g_state.abort_up_to_job_id.load() >= active_job_id`) and `mparams.progress_callback = &qnx_load_progress_cb` (returns `false` when aborted to interrupt `llama_model_load_from_file()`).
   * In `run_inference_job()`: when `llama_process(...) == 2` (`GGML_STATUS_ABORTED`) or `abort_up_to_job_id >= job_id`, increment `aborted_requests`, call `llama_memory_clear(llama_get_memory(g_state.active_ctx), true)`, flush `[aborted]\n`, and close out readers cleanly.
   * Replace `cv.notify_all()` in `signal_handler` with a self-pipe or `MsgSendPulse` wake to the dispatch/worker loop (async-signal-safe).

#### Phase 1 Hardware Verification
```sh
# 1. Verify /dev/llm/status snapshot & permissions
cat /dev/llm/status
echo "bad" > /dev/llm/status   # Expect EROFS / Permission denied

# 2. Verify /dev/llm/ctl runtime commands
echo "max_tokens=128" > /dev/llm/ctl && cat /dev/llm/status
echo "preload nemotron" > /dev/llm/ctl && sleep 5 && cat /dev/llm/status
echo "Write a 200-word essay on microkernels." > /dev/llm/nemotron
sleep 1 && echo "abort" > /dev/llm/ctl   # Verify aborted_requests increments & cat exits cleanly
echo "evict" > /dev/llm/ctl && sleep 1 && cat /dev/llm/status  # Verify free_ram_mb recovers

# 3. Regression: verify Core 0 jitter remains < 20 us
./rt_watchdog --duration 30 --prio 50 --runmask 0x01
```

---

### Phase 2 — Grammar-Constrained JSON Output (`/dev/llm/nemotron-json`)

#### Target Scope & File Boundary
* Create: `src/resmgr/json_grammar.hpp` (bounded robotics/control GBNF grammar constant + JSON error wrapper helper)
* Modify: `src/resmgr/main.cpp`

#### Actionable Specifications
1. **Decouple `model_key` from `device_alias`:**
   * Add `std::string model_key;` (`"nemotron"`, `"gemma"`) and `bool enforce_json = false;` to `LlmDevice`.
   * Update `ensure_model_loaded()` to compare `g_state.active_model_key == dev->model_key` so `/dev/llm/nemotron` and `/dev/llm/nemotron-json` share the resident Nemotron GGUF with zero reload/eviction penalty.
   * Mount `/dev/llm/nemotron-json` (`S_IFCHR | 0666`, `model_key = "nemotron"`, `enforce_json = true`) whenever `--nemotron` is configured (or mount with `<unset>` model returning JSON error on inference if omitted).
2. **Bounded Robotics/Control GBNF Grammar (`kControlJsonGrammar`):**
   * Pre-defined fixed GBNF schema (`grammar_root = "root"`):
     ```ebnf
     root   ::= "{" ws "\"action\":" ws action "," ws "\"speed\":" ws num "," ws "\"reason\":" ws str "}"
     action ::= "\"STOP\"" | "\"SLOW\"" | "\"PROCEED\""
     num    ::= ("0" | [1-9][0-9]*) ("." [0-9]{1,2})?
     str    ::= "\"" [^"\\\n\r]{1,64} "\""
     ws     ::= [ ]?
     ```
     (Single-space `ws` prevents degenerate whitespace token loops; bounded string length prevents mid-object `max_tokens` truncation.)
3. **Sampler Chain Ordering & Exception Safety:**
   * For `dev->enforce_json`:
     1. Build/cache `llama_sampler * grammar_smpl = llama_sampler_init_grammar(vocab, kControlJsonGrammar, "root")` on the active model; null-check (on failure emit `{"error":"grammar_init_failed"}\n`). Reset via `llama_sampler_reset(grammar_smpl)` between requests.
     2. Chain order MUST place grammar **first**: `grammar_smpl` -> `temp(0.2f)` -> `top_p(0.95f, 1)` -> `dist(42)` (or greedy `llama_sampler_init_greedy()` for maximum determinism).
     3. Wrap `llama_sampler_sample()` in `try { ... } catch (const std::exception & e)` to guarantee no uncaught `llama-grammar.cpp` exception crashes the daemon.
     4. Call `llama_token_to_piece(vocab, tok, piece, sizeof(piece), 0, false)` (`special=false`) so control tokens never leak into JSON.
     5. Wrap error/abort outcomes as valid JSON (`{"error":"aborted"}\n` or `{"error":"decode_failed"}\n`).
4. **Single-Flight Admission on `/dev/llm/nemotron-json`:**
   * If a client writes to `/dev/llm/nemotron-json` while an inference job is already active or queued on that device, return `EBUSY` (avoiding silent prompt concatenation or accidental cancellation of an in-flight robotics query).

#### Phase 2 Hardware Verification
```sh
echo '{"obstacle_m":0.4,"zone":"aisle_3"}' > /dev/llm/nemotron-json
cat /dev/llm/nemotron-json | python3 -m json.tool   # Must parse with 0 syntax errors
# Verify no eviction when alternating with /dev/llm/nemotron:
echo "Say ok." > /dev/llm/nemotron && cat /dev/llm/nemotron
cat /dev/llm/status   # Confirm active_model stays "nemotron" without eviction
./rt_watchdog --duration 30 --prio 50 --runmask 0x01
```

---

### Phase 3 — Real-Time Control Client (`examples/rt_control_client.cpp`) & Kernel Trace (`scripts/capture_qnx_trace.sh`)

#### Target Scope & File Boundary
* Create: `examples/rt_control_client.cpp`, `scripts/capture_qnx_trace.sh`
* Modify: `CMakeLists.txt` (add `rt_control_client` target + install), `scripts/build_qnx.sh` (build + `ntoaarch64-objdump` audit `rt_control_client`), `src/watchdog/rt_watchdog.cpp` (add `--threshold-us <double>` optional flag defaulting to `50.0` so existing behavior stays backward-compatible while allowing `--threshold-us 20.0`).

#### Actionable Specifications
1. **`examples/rt_control_client.cpp` Topology & Lock-Free Handoff:**
   * **Startup Order (Critical):**
     1. Spawn the low-priority LLM I/O worker thread (`SCHED_RR prio=10`) **first**, and immediately inside that thread call `pin_thread_runmask(0x02ULL)` (Core 1).
     2. **After** worker initialization barrier, call `mlockall(MCL_CURRENT | MCL_FUTURE)`, `pin_thread_runmask(0x01ULL)` (Core 0), and `sched_setscheduler(0, SCHED_FIFO, prio=50)` on the RT main thread.
   * **Shared Atomic Slot:** Fixed-size cache-line-padded `struct ControlSetpoint { uint64_t seq; uint64_t timestamp_ns; uint8_t action; float speed; bool valid; }` updated atomically by the worker and read lock-free by the Core 0 1 kHz `TIMER_PRECISE` loop (zero mutexes, zero heap allocations, zero syscalls in the RT loop). If `now_ns - setpoint.timestamp_ns > stale_ms * 1e6`, Core 0 enters local safe-stop (`STOP`, `speed = 0.0`).
   * **Worker I/O (`O_NONBLOCK` + `select()` + `/dev/llm/ctl`):** Periodically (`--query-ms 2000`) writes a simulated LiDAR/telemetry prompt to `/dev/llm/nemotron-json`, waits using `select()` with finite timeout (`--llm-timeout-ms 5000`), parses the returned JSON `action`/`speed` with a tiny zero-dependency string scanner, and writes `abort` to `/dev/llm/ctl` if the deadline expires.
   * **CLI & Output:** `--duration <sec> --query-ms <ms> --stale-ms <ms> --csv <path>`; outputs 1 kHz Core 0 jitter percentiles (`min/p50/p99/p99.9/max`) and `> 20 µs` violation count.
2. **`scripts/capture_qnx_trace.sh` (QNX `/bin/sh`):**
   * Checks `command -v tracelogger` (`/usr/sbin/tracelogger`) and verifies instrumented kernel (`tracelogger -n1 -d1 >/dev/null 2>&1` or exits cleanly explaining `procnto-smp-instr` is required).
   * Launches `tracelogger` pinned off Core 0 (`on -C 1 -p 20 tracelogger -w -n 4 -s 32 -F -c -f /dev/shmem/neutrino.kev` — RAM-only ring buffer `<= 32 MB`, filtered event classes `THREAD` + `INT` + `USER`) during a 5-second run of `rt_watchdog --duration 5 --prio 50 --runmask 0x01 --trace --threshold-us 20.0` while `neutrino-llm-resmgr` runs on Cores 1–3.
   * Copies `/dev/shmem/neutrino.kev` to `evidence/neutrino_v2.kev` **after** `rt_watchdog` finishes, removes `/dev/shmem/neutrino.kev`, and runs `traceprinter -f evidence/neutrino_v2.kev | head -n 50` to summarize user markers and Core 0 thread residency.

#### Phase 3 Hardware Verification
```sh
# 1. Verify standalone 1 kHz RT control client while nemotron-json serves queries
./rt_control_client --duration 30 --query-ms 2000 --stale-ms 6000 --csv rt_control_jitter.csv
# Expect max < 20.0 us on Core 0 and deterministic safe-stop during simulated timeout/abort

# 2. Capture kernel trace (on procnto-smp-instr image)
./capture_qnx_trace.sh
```

---

### Phase 4 — Linux vs. QNX Comparative Benchmark Suite (`benchmarks/linux_vs_qnx/`)

#### Target Scope & File Boundary
* Create: `benchmarks/linux_vs_qnx/linux_rt_watchdog.cpp`, `benchmarks/linux_vs_qnx/Makefile`, `benchmarks/linux_vs_qnx/run_linux_ollama_bench.sh`, `docs/benchmarks/LINUX_VS_QNX.md`
* Note: Kept completely out of root `CMakeLists.txt` so `scripts/build_qnx.sh` remains untouched.

#### Actionable Specifications
1. **`linux_rt_watchdog.cpp` (Exact Algorithmic Parity with QNX `rt_watchdog`):**
   * `mlockall(MCL_CURRENT | MCL_FUTURE)` + stack pre-fault (`memset` 64 KB stack buffer) + `sched_setscheduler(0, SCHED_FIFO, prio=50)` (exits non-zero if `EPERM`, never silently falling back to `SCHED_OTHER`) + `sched_setaffinity()` (`--runmask`).
   * Uses `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next_ts, nullptr)` at `1 kHz` (`1,000,000 ns`), discards `10` warmup ticks (`10 ms`), anchors `t0_ns` on tick 10, detects missed-period overruns (`now_ns > expected_ns + period_ns`), writes identical `tick,jitter_us` CSV, and prints `min / p50 / p99 / p99.9 / max` and `> 20 us` / `> 50 us` counts.
   * Logs Linux kernel `uname -a` (`PREEMPT` vs `PREEMPT_RT`), `/proc/sys/kernel/sched_rt_runtime_us`, CPU frequency governor, and pre/post BCM2711 SoC temperature (`vcgencmd measure_temp`).
2. **`run_linux_ollama_bench.sh` (Fair 2×2 Benchmark Matrix on Same Raspberry Pi 4B):**
   * **Baseline A1 (Idle):** `linux_rt_watchdog` on Core 0 with no LLM load.
   * **Baseline A2 (Apples-to-Apples `llama.cpp b12911`):** Same `llama.cpp b12911` C++ binary compiled for Linux `aarch64` (`-march=armv8-a`, `--no-mmap`, `-t 3`, `-c 2048`, identical Nemotron-4B GGUF), tested both unpinned (`0x0f`) and pinned (`taskset -c 1-3` vs `taskset -c 0`).
   * **Baseline B (Stock Ollama HTTP Stack):** `ollama run nemotron-mini` / `gemma2:2b` (`num_thread=3`, `num_ctx=2048`) tested both default unpinned and `taskset -c 1-3`, explicitly separating kernel scheduling jitter from Go/HTTP/JSON transport overhead.
   * Saves CSVs and prints a Markdown comparison table into `docs/benchmarks/LINUX_VS_QNX.md`.

#### Phase 4 Hardware Verification
```bash
# On Raspberry Pi 4B booted into Linux (Raspberry Pi OS 64-bit):
cd benchmarks/linux_vs_qnx && make
sudo ./run_linux_ollama_bench.sh /path/to/nemotron-mini-4b-instruct-q4_k_m.gguf
```

---

### Phase 5 — Lightweight Multimodal IPC Pipeline (Isolated `whisper.cpp` STT + Zero-OpenCV Vision Bridge)

#### Target Scope & File Boundary
* Create: `scripts/fetch_whisper.sh`, `patches/whisper-qnx-aarch64.patch`, `src/clients/stt_client.cpp`, `src/clients/vision_bridge.cpp`, `scripts/build_multimodal_qnx.sh`
* Note: Built in an isolated `build-multimodal/` directory (never linked into `neutrino-llm-resmgr`) to prevent `ggml 1.1.1` symbol collisions.

#### Actionable Specifications
1. **Isolated `whisper.cpp` Build (`scripts/fetch_whisper.sh` + `patches/whisper-qnx-aarch64.patch`):**
   * Pins an immutable `whisper.cpp` release tag, applies QNX 8.0 `ggml` fixes (`aarch64le` arch detection, `syspage.h` instead of `getauxval`, 8 MB pthread worker stack, `asinfo.h` RAM query, QNX cluster affinity), configures with `-DGGML_NATIVE=OFF -DGGML_CPU_ALL_VARIANTS=OFF -DGGML_CPU_ARM_ARCH=armv8-a -DGGML_OPENMP=OFF -DBUILD_SHARED_LIBS=OFF`, and audits `neutrino-stt-client` with `ntoaarch64-objdump` for zero disallowed ARMv8.2+/SVE opcodes.
2. **Offline Voice STT Client (`src/clients/stt_client.cpp` -> `neutrino-stt-client`):**
   * Uses `ggml-tiny.en-q5_0.bin` (~31 MB weights, block size 32 compatible with `n_state=384`; ~180 MB runtime RSS) pinned to Cores 1–3 (`0x0e` via QNX cluster pinning) at `SCHED_RR prio=10`.
   * Reads 16 kHz mono WAV/PCM files (or POSIX stdin pipe), transcribes speech offline, wraps output in a safe delimiter (`[VOICE_INPUT]: "..."`), checks `free_ram_mb >= 512` via `/dev/llm/status` before dispatching when Nemotron-4B is active (or runs ephemerally and exits before LLM decode), and writes directly into `/dev/llm/gemma` or `/dev/llm/nemotron-json` over POSIX `open`/`write`/`read`.
3. **Zero-OpenCV Vision / Sensor-Fusion Bridge (`src/clients/vision_bridge.cpp` -> `neutrino-vision-bridge`):**
   * Zero OpenCV dependency: reads PPM/PNG frames (via QNX sysroot `libpng` or raw PPM) or structured UDP/POSIX sensor packets, computes lightweight frame-diff / bounding-region heuristics on Cores 1–3 (`0x0e`), applies change-detection + rate-limiting (`<= 0.5 Hz`, skips write if `/dev/llm/nemotron-json` returns `EBUSY`), and writes compact scene summaries (`{"objects":[{"cls":"person","dist_m":1.2}]}`) into `/dev/llm/nemotron-json`.

#### Phase 5 Hardware Verification
```sh
# 1. Verify zero ARMv8.2+/SVE opcodes on new binaries
ntoaarch64-objdump -d build-multimodal/neutrino-stt-client | grep -E '\b(sdot|udot|smmla|ummla|fmmla|bfmmla|rdvl|addvl)\b'

# 2. End-to-end multimodal IPC & 8 GB RAM headroom check (Gemma 2 2B active)
./neutrino-stt-client --model /data/models/ggml-tiny.en-q5_0.bin --wav /data/samples/cmd.wav --target /dev/llm/gemma
./neutrino-vision-bridge --ppm /data/samples/scene.ppm --target /dev/llm/nemotron-json
cat /dev/llm/status   # Verify free_ram_mb stays well above 3.5 GB (>= 4.5 GB ceiling respected)

# 3. Regression: verify Core 0 RT jitter under multimodal + LLM activity
./rt_watchdog --duration 30 --prio 50 --runmask 0x01 --threshold-us 20.0
```
