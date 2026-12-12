# Neutrino-LLM

* **Author:** Axel N
* **Date:** 2026-11-30

## Overview

Neutrino-LLM is a QNX 8.0 open-source porting layer and native inference service for `llama.cpp` targeting the Raspberry Pi 4 Model B (8 GB RAM, Broadcom BCM2711 Cortex-A72 `aarch64le` with ARMv8.0-A NEON) as primary hardware and QEMU `x86_64` as a secondary functional check. It is structured as a new repository created during the QNX Global Hackathon submission window (ending 2026-12-15) with no upstream fork, targeting the **Open-Source Contribution & Ports** category plus the **Best Use of QNX-Specific Technologies (\$3,500)** and **Best Codelab / Tutorial (\$3,500)** bonus prizes.

Instead of running an HTTP server (`llama-server`) on a separate Linux SoC or calling cloud REST APIs, Neutrino-LLM compiles `libllama`/`libggml` natively for QNX 8.0 (`aarch64le`), exposes GGUF `Q4_K_M` models (NVIDIA Nemotron-Mini-4B-Instruct and Google Gemma 2 2B / Gemma 3 4B) as QNX pathname endpoints under `/dev/llm/`, and pairs the daemon with a `1 kHz` `SCHED_FIFO` watchdog (`rt_watchdog`) and a `claat`-formatted QNX Codelab to measure and document real-time interference under CPU saturation.

---

## Analysis

### Reviewer Status

All seven Goldfish lenses ran from zero prior conversation context in parallel (direct root dispatch after `egm-synthesizer` reported no subagent-spawning or file-writing tools in its sandbox).

| Reviewer | Lens | Status |
| :--- | :--- | :--- |
| `egm-design` | Hostile Design Critic | completed |
| `egm-codebase-details` | QNX Technical Auditor | completed |
| `egm-zoom-out` | Skeptical Architect | completed |
| `egm-comprehension` | Naive Reader | completed |
| `egm-implementation-readiness` | Implementation Readiness | completed |
| `egm-structural` | Structural Validator | completed |
| `egm-inventive-catalyst` | Inventive Catalyst (TRIZ) | completed |

### Deduplicated Findings by Severity

#### Blockers

1. **Non-Duplication & Track Eligibility vs. Existing QNX `llama.cpp` Packages, PR #353, and Codelab** (`egm-zoom-out`, `egm-comprehension`, `egm-codebase-details`, `egm-design`, `egm-structural`)
   * **Discrepancy:** QNX's package repository (`https://repo.oss.qnx.com/8.0.3/extra`) already ships `llama.cpp`, `llama.cpp-libs`, `llama.cpp-dev`, `llama.cpp-vulkan`, and `llama-server`. `qnx-ports/build-files` already has open PR #353 (`b12778`, tested only on `x86_64` QEMU, untested on `aarch64le` hardware) and PR #290 (`qnx-b8522`). `github.com/qnx/codelabs` already publishes `running-llama-cpp-qnx` (`markdown/llama.cpp/llama.cpp.md`). Pitching Neutrino-LLM simply as a "new `llama.cpp` port" risks rejection as duplicate work.
   * **Recommendation:** Run a Day-1 verification gate on the flashed Raspberry Pi 4: install `llama.cpp` and `llama.cpp-dev` from `apk` and test a `Q4_K_M` model. Document any concrete failures (`SIGILL` from ARMv8.2+ opcodes, 256 KB worker-thread stack crashes, or missing `/dev/llm` IPC) as empirical justification. Keep the `ports/llama.cpp/` layer minimal and upstreamable to `qnx-ports/build-files` (building on/complementary to PR #353), and differentiate the project and Codelab around hardware-verified BCM2711 `aarch64le` execution, `/dev/llm` QNX Resource Manager IPC, and mixed-criticality `rt_watchdog` behavior.

2. **Missing `getauxval()` in QNX 8.0 & Underspecified `ggml-cpu` ARMv8.0-A CMake Flags** (`egm-codebase-details`, `egm-implementation-readiness`, `egm-design`)
   * **Discrepancy:** QNX 8.0's `<sys/auxv.h>` provides `auxv_t *_auxv`, but has **no `getauxval()`, `AT_HWCAP`, or `AT_HWCAP2`**. Upstream `ggml/src/ggml-cpu/arch/arm/cpu-feats.cpp` and multi-variant ARM dispatch rely on `getauxval(AT_HWCAP)` / `AT_HWCAP2`, which will fail to build or misdetect features on QNX. Additionally, `GGML_CPU_ALL_VARIANTS` and `GGML_CPU_ARM_ARCH` are mutually exclusive in `ggml/src/CMakeLists.txt`.
   * **Recommendation:** Pin an immutable upstream `llama.cpp` tag/commit SHA (Gemma-3-capable, `>= b12778`) with SHA-256 verification. Pass `-DGGML_NATIVE=OFF -DGGML_CPU_ALL_VARIANTS=OFF -DGGML_CPU_KLEIDIAI=OFF -DGGML_CPU_ARM_ARCH=armv8-a -DGGML_OPENMP=OFF` in `common.mk`, guard any remaining `getauxval()` calls under `#ifdef __QNXNTO__` using `<sys/syspage.h>` / `<aarch64/syspage.h>` (`SYSPAGE_ENTRY(cpuinfo)->flags` for `AARCH64_CPU_FLAG_SIMD`), and add a mandatory `ntoaarch64-objdump -d` check verifying zero `sdot`/`udot`/`smmla`/`fmmla`/SVE opcodes in compiled `aarch64le` binaries.

3. **`-Wl,-z,stack-size` Does Not Resize Worker Thread Stacks** (`egm-codebase-details`, `egm-design`, `egm-implementation-readiness`)
   * **Discrepancy:** Linker flags (`-Wl,-z,stack-size=8388608`) only resize the **main** thread (QNX default 512 KB). Worker threads created via `pthread_create(..., NULL, ...)` or C++ `std::thread` in `ggml_threadpool` still default to **256 KB** on QNX 8.0 and will `SIGSEGV` under deep graph or tokenizer recursion.
   * **Recommendation:** Patch `ggml`'s thread creation path (`#ifdef __QNXNTO__`) to use `pthread_create` with `pthread_attr_setstacksize(&attr, ...)` (e.g., 2–8 MB per worker thread, verifying RAM impact on 4 threads) rather than relying solely on linker flags.

4. **Undefined `/dev/llm` IPC Protocol, Blocking `MsgSend` Freeze, Concurrency, and `shm_open` Lifecycle** (`egm-design`, `egm-codebase-details`, `egm-implementation-readiness`, `egm-comprehension`, `egm-structural`, `egm-zoom-out`, `egm-inventive-catalyst`)
   * **Discrepancy:** Naming `resmgr_attach`, `iofunc_*`, `MsgReceive`/`MsgReply`, and `shm_open` leaves critical mechanics contradictory or unstated:
     * `resmgr_attach()` runs inside a `dispatch_create()` / `thread_pool_create()` loop rather than raw `MsgReceive`/`MsgReply`.
     * At Cortex-A72 CPU speeds (~1.5–4 tokens/s inferred for 4B `Q4_K_M`), holding a `resmgr` handler inside `llama_decode()` blocks clients for minutes and starves the resource manager thread pool.
     * `llama_context` is not thread-safe across concurrent `llama_decode()` calls; multi-client behavior, `io_unblock` (`Ctrl-C` / `SIGKILL` cancellation), and `-D_QNX_SOURCE` (required when compiling C++17/20 with QNX extensions) are unspecified.
     * Global named `shm_open` paths risk zombie RAM leaks on `SIGKILL`, `SIGBUS` via `ftruncate`, and cross-client data exposure; meanwhile, text prompts and tokens are small enough that `MsgSend`/`MsgReply` or `iofunc_notify` may be simpler unless zero-copy SHM is strictly scoped via QNX `shm_create_handle()` / `shm_open_handle()`.
   * **Recommendation:** Choose explicitly before drafting between: (A) simple idiomatic POSIX `open`/`write`/`read` + `iofunc_notify` (`MsgSend`/`MsgReply`, dropping `shm_open` in v1 so shell tools like `echo > /dev/llm/...` work out of the box), or (B) a versioned `include/dev_llm.h` `devctl()` + PID-scoped `shm_create_handle()` (`SHM_ANON`) + SPSC ring buffer + `MsgDeliverEvent` pulse protocol. In either option, decouple the fast `resmgr` dispatch pool from a single serialized inference worker per active context, implement `io_unblock` and `io_close_ocb` teardown, and compile with `-D_QNX_SOURCE`.

5. **Dual-Model Simultaneous Residency Exceeds Practical 8 GB RAM Headroom** (`egm-design`, `egm-zoom-out`, `egm-inventive-catalyst`, `egm-implementation-readiness`, `egm-structural`, `egm-codebase-details`)
   * **Discrepancy:** Keeping both Nemotron-Mini-4B `Q4_K_M` (~2.6 GB) and Gemma 3 4B `Q4_K_M` (~2.6 GB) or Gemma 2 2B (~1.6 GB) resident simultaneously with KV caches, `ggml` compute arenas, VideoCore reserved memory, and QNX OS services leaves little headroom on an 8 GB RPi 4 (QNX has no swap overcommit) and risks `ENOMEM`. Hardcoding `/dev/llm/nemotron` and `/dev/llm/gemma` also limits reuse.
   * **Recommendation:** Parameterize `/dev/llm/<alias>` at daemon startup (`--mount /dev/llm/<name> --model <path.gguf> --ctx <n>`), cap `n_ctx` (e.g., 2048), and commit either to **one active loaded model at a time** (on-demand loading/eviction or CLI switch) or explicitly pair Nemotron-Mini-4B with Gemma 2 2B within a verified `< 6.5 GB` RSS budget.

6. **Priority Inheritance, Shared L2/DRAM Bus Contention, and Timer Quantization Threaten `< 50 µs` `rt_watchdog` Target** (`egm-design`, `egm-codebase-details`, `egm-inventive-catalyst`, `egm-implementation-readiness`, `egm-structural`)
   * **Discrepancy:** Standard `resmgr_attach` channels inherit the caller's thread priority on `MsgSend()`, risking unintended priority boosting of LLM threads. Even with `_NTO_CHF_FIXED_PRIORITY` (`ChannelCreate` + `dispatch_create_channel`), BCM2711 shares a 1 MB L2 cache and LPDDR4 bus across all 4 Cortex-A72 cores; 4-core NEON GEMV/GEMM saturation plus SD `mmap` page faults and standard tick-quantized `nanosleep`/`timer_create` (typically 1 ms system tick) will exceed `50 µs` jitter.
   * **Recommendation:** Create the `resmgr` channel with `_NTO_CHF_FIXED_PRIORITY` (and run LLM workers at fixed low priority, sharing zero mutexes with `rt_watchdog`). In `rt_watchdog`, call `mlockall(MCL_CURRENT | MCL_FUTURE)`, use `TimerCreate(CLOCK_MONOTONIC, &ev)` with `SIGEV_PULSE` + `TIMER_ABSTIME | TIMER_PRECISE` (verifying `ClockPeriod` / tickless support), and time intervals with `ClockCycles()` / `SYSPAGE_ENTRY(qtime)->cycles_per_sec`. Benchmark both shared-core contention (`0x0F`) and core-isolated (`ThreadCtl(_NTO_TCTL_RUNMASK)` Core 0 RT vs Cores 1–3 LLM, or QNX Adaptive Partitioning `aps`), load models with `--no-mmap` or pre-fault before measurement, and report min/p50/p99/p99.9/max alongside an identical Linux baseline on the same Pi 4.

7. **Day-1 Raspberry Pi 4 (`bcm2711-rpi4`) QSTI/BSP Availability & 15-Day Schedule Risk** (`egm-design`, `egm-zoom-out`, `egm-structural`, `egm-codebase-details`, `egm-comprehension`)
   * **Discrepancy:** `/home/axelnez/qnx800/images/` currently contains only `rpi5`, not `bcm2711-rpi4`. Booting RPi 4 8 GB under QNX 8.0 (`qnx6` filesystem for >2 GB GGUF files, >3 GB DMA visibility, Ethernet/serial) is an unverified Day-1 prerequisite with a hard deadline on 2026-12-15.
   * **Recommendation:** Gate Day 1 on booting `bcm2711-rpi4` QSTI/BSP, verifying 8 GB RAM in `pidin info`, and testing `apk` `llama.cpp`. Define an explicit fallback to `rpi5` (already present in `~/qnx800/images/rpi5`) if `bcm2711-rpi4` QSTI/BSP cannot be obtained on Day 1.

#### Majors

8. **Toolchain `CPUVARDIR=aarch64le` vs `CMAKE_SYSTEM_PROCESSOR=aarch64` Conflict & Flag Isolation** (`egm-codebase-details`, `egm-structural`, `egm-implementation-readiness`)
   * Setting `CMAKE_SYSTEM_PROCESSOR=aarch64` breaks QNX toolchain files that derive `-Vgcc_nto${CMAKE_SYSTEM_PROCESSOR}` directly (`gcc_ntoaarch64` does not exist; `gcc_ntoaarch64le` is required). Keep compiler target selection bound to `CPUVARDIR`, map `CMAKE_SYSTEM_PROCESSOR=aarch64` + `-DGGML_SYSTEM_ARCH=ARM`, and gate all ARM vs `x86_64` flags per `CPUVARDIR`.

9. **Missing Staging Interface, Sysroot Isolation, and Repo Layout Separation** (`egm-structural`, `egm-implementation-readiness`)
   * Installing directly into `$QNX_TARGET/aarch64le/usr` risks colliding with `apk` `llama.cpp-dev` files; mixing third-party port files (`ports/llama.cpp/`) with first-party QNX code (`src/devllm/`, `benchmarks/rt_watchdog/`) blocks clean upstream PRs. Use an isolated staging prefix (`build/stage/$(CPUVARDIR)` / `/opt/neutrino-llm`), root OSI `LICENSE`, and strict `.gitignore` for fetched upstream sources and `.gguf` weights.

10. **Thermal Throttling & Lack of Observability (`slog2` / `tracelogger`)** (`egm-design`, `egm-codebase-details`, `egm-inventive-catalyst`, `egm-implementation-readiness`)
    * Sustaining 4-core NEON load on BCM2711 induces thermal throttling (~80°C), skewing jitter and throughput numbers. Add active cooling, log SoC temperature/clock frequency pre/post benchmark, emit `slog2f()` diagnostics in `/dev/llm`, and emit `TraceEvent()` markers in `rt_watchdog` for `tracelogger` (`.kev`) root-cause triage.

11. **`x86_64` QEMU CI Blind Spot & Gated Hugging Face Gemma Downloads** (`egm-implementation-readiness`, `egm-comprehension`, `egm-structural`, `egm-inventive-catalyst`)
    * `x86_64` QEMU CI never catches `aarch64le` `SIGILL` bugs and cannot validate `< 50 µs` RT jitter (due to host hypervisor scheduling). Use a tiny (<50 MB) public-domain GGUF fixture + `--ci-smoke` mode in QEMU `x86_64` for IPC/crash-cleanup CI, pair it with `ntoaarch64-objdump` opcode verification on `aarch64le` outputs, and specify ungated GGUF URLs (or explicit `HF_TOKEN` steps) plus SHA-256 checksums for Gemma/Nemotron downloads.

12. **`qnx/codelabs` Schema Compliance, Hosting URL, and Anti-Drift Timing** (`egm-structural`, `egm-implementation-readiness`, `egm-zoom-out`, `egm-design`)
    * `github.com/qnx/codelabs` requires exact front-matter (`id` distinct from `running-llama-cpp-qnx`, `tags` strictly one of `beginner`/`intermediate`/`advanced`, `published`, `status`), `Duration:` headers, and `claat export -f html` rendering for a live Devpost Codelab URL. Keep raw notes until Component 1–3 interfaces freeze (around Day 10) before finalizing the `claat` artifact.

#### Nits

13. **Linker Flag Syntax & `-lsocket` Scoping** (`egm-implementation-readiness`, `egm-codebase-details`): Verify `qcc` syntax (`-Wl,-z,stack-size=8388608` vs comma form) against `/home/axelnez/qnx800`, and scope `-lsocket` to networking targets (`llama-server` / `httplib`) rather than core `libllama` / `/dev/llm` if networking is disabled.
14. **Header Precision (`<sys/syspage.h>` vs `<sys/asinfo.h>`)** (`egm-codebase-details`): Use `<sys/syspage.h>` for `SYSPAGE_ENTRY(qtime)->cycles_per_sec` and `SYSPAGE_ENTRY(cpuinfo)`; `<sys/asinfo.h>` only provides `walk_asinfo()` for physical memory regions.
15. **UTF-8 Multi-Byte Boundary Buffering & Stop-Token Framing** (`egm-design`): Buffer incomplete UTF-8 sequences inside `/dev/llm`'s detokenizer before emitting bytes to clients, and define explicit end-of-generation (`EOF` or record framing) semantics.
16. **Evidence Capture & Glossary for Dual Audiences** (`egm-structural`, `egm-comprehension`): Add a reproducible `scripts/collect-evidence.sh` (capturing `uname -a`, `pidin`, `/dev/llm` runs, and `rt_watchdog` CSVs under `evidence/`) and a brief glossary bridging QNX RTOS and LLM terms for judges.

---

### TRIZ Contradictions & Ideal Final Result (`egm-inventive-catalyst`)

| Contradiction | Inventive Transform | Trade-off Accepted | Ideal Final Result (IFR) |
| :--- | :--- | :--- | :--- |
| 100% 4-core LLM saturation vs. `< 50 µs` `rt_watchdog` jitter | **Segmentation** (`RUNMASK` Core 0 vs Cores 1–3 / `aps`) + **Preliminary Action** (`mlockall`, `--no-mmap`) | ~25% lower peak LLM throughput when 1 core is reserved; shared L2/DRAM bus still requires measurement | `rt_watchdog` meets its latency ceiling with zero manual tuning while LLM workers consume all remaining idle CPU cycles |
| Simultaneous `/dev/llm/nemotron` & `/dev/llm/gemma` paths vs. 8 GB RAM | **Cheap Dispensables** + **Segmentation** (lightweight pathname mount, single-active-slot on-demand model context, capped `n_ctx`) | Cold-start load delay when switching models; concurrent cross-model requests serialize | Both model paths remain addressable with low idle memory footprint and zero OOM |
| Synchronous `MsgSend`/`read` simplicity vs. token streaming | **Extraction** + **Inversion** (fast `resmgr` dispatch pool decoupled from single inference worker + `iofunc_notify` / pulse wakeup) | Clients use non-blocking `read`/`poll` or async `devctl` + pulse rather than one blocking `MsgSend` | Idiomatic QNX I/O streams tokens incrementally without starving the `resmgr` pool |
| Zero-copy `shm_open` speed vs. microkernel fault isolation | **Segmentation** + **Beforehand Cushioning** (`SHM_ANON` + PID-scoped `shm_create_handle`, server-owned sizing, `io_close_ocb` cleanup) | Per-session `mmap`/teardown overhead vs global arena (or eliminated entirely if `MsgSend` proves sufficient) | Payload transfer incurs minimal overhead while clients cannot corrupt server state or leak `/dev/shmem` |
| Non-forking upstream hygiene vs. QNX-native differentiation | **Extraction** (minimal upstreamable `ports/llama.cpp/` patch strictly separated from `src/devllm/` & `benchmarks/rt_watchdog/`) | `/dev/llm` uses only public `llama.h` C APIs | Upstream `qnx.patch` stays clean and PR-ready while QNX IPC and RT validation evolve independently |

---

## Goals vs. Non-Goals

### In-Scope Goals
* **Hardware-Validated `aarch64le` `llama.cpp` Build Layer (`ports/llama.cpp/`):** Non-forked upstream fetch (pinned tag `>= b12778` + SHA-256), `qnx-ports/build-files`-compatible `Makefile`/`common.mk`/`qnx.nto.toolchain.cmake`, minimal guarded `qnx.patch` (fixing `getauxval()`, worker-thread `pthread_attr_setstacksize()`, and ARMv8.0-A NEON flags), isolated staging output, and `ntoaarch64-objdump` opcode verification.
* **Native QNX `/dev/llm` Resource Manager (`src/devllm/`):** C/C++ resource manager (`dispatch_create_channel` with `_NTO_CHF_FIXED_PRIORITY`, `resmgr_attach`, `iofunc_*`, `-D_QNX_SOURCE`, `slog2`, `io_unblock`/`io_close_ocb`) serving parameterized GGUF models (Nemotron-Mini-4B-Instruct and Gemma 2 2B / Gemma 3 4B `Q4_K_M`) within an 8 GB RAM budget, plus a sample client.
* **Mixed-Criticality `rt_watchdog` Benchmark (`benchmarks/rt_watchdog/`):** `1 kHz` `SCHED_FIFO` periodic loop using `TIMER_PRECISE` + `SIGEV_PULSE` + `ClockCycles()` + `mlockall()` + `TraceEvent()`, comparing shared-core vs core-pinned/`aps` execution on Raspberry Pi 4 and Linux baseline on the same board, outputting CSV percentiles.
* **Reproducible `claat` Codelab & Evidence (`codelab/`, `evidence/`):** Unique-ID `qnx/codelabs`-compliant markdown validated with `claat export -f html`, plus QEMU `x86_64` functional smoke testing and a 3-minute hardware demo video.

### Out-of-Scope Non-Goals
* Forking `llama.cpp` or committing upstream `llama.cpp` / `.gguf` weights into the Neutrino-LLM repository.
* Exposing an HTTP/OpenAI REST server or GPU/Vulkan offload on Raspberry Pi 4 (VideoCore VI lacks Vulkan compute support needed here; CPU ARMv8.0-A NEON is the target).
* Multi-node/distributed inference, model training/fine-tuning, or guaranteeing sub-50 µs real-time jitter inside QEMU `x86_64` CI (QEMU is functional-only).
* Supporting QNX SDP 7.1 or simultaneously keeping two 4B models resident in 8 GB RAM if RSS exceeds safe headroom.

---

## Alternatives Weighed

1. **Fork `llama.cpp` and embed `/dev/llm` directly inside the fork**
   * *Rejected by author & QNX rules:* Violates the Open-Source Contribution & Ports rule ("Do not submit a fork of the upstream project") and mixes third-party build fixes with first-party QNX daemon code.
2. **Consume `llama.cpp-server` over localhost HTTP sockets**
   * *Rejected by author:* Adds HTTP/JSON parsing overhead, requires TCP/loopback networking (`io-sock`), bypasses native QNX pathname resolution and synchronous IPC/priority controls, and duplicates QNX's existing `running-llama-cpp-qnx` codelab.
3. **Cloud REST API inference (e.g., `qnx/projects/ai-services-rest-examples`) or Dual-SoC Linux + QNX**
   * *Rejected by author:* Requires cloud connectivity and cellular OpEx or a second Linux SoC ($80–$250 hardware BOM), violating offline single-SoC embedded consolidation.
4. **Consume `repo.oss.qnx.com/8.0.3/extra` `llama.cpp-dev` unmodified without a Day-1 hardware check**
   * *Deferred to Day-1 Verification Gate:* If `apk` `llama.cpp-libs` crashes on BCM2711 Cortex-A72 (`SIGILL` or 256 KB worker stack) or lacks required stack/thread patches, our custom `ports/llama.cpp/` build layer is strictly required; if `apk` works cleanly on RPi 4, we must decide whether to submit an upstream PR delta to `qnx-ports/build-files` PR #353 and link `/dev/llm` against the validated build.
5. **Keep both 4B models (`nemotron` + `gemma`) resident simultaneously in 8 GB RAM**
   * *Rejected based on Goldfish design/economics review:* Concurrent 4B weights + KV caches + compute buffers + OS overhead risk `ENOMEM` on QNX (no swap). Replaced by parameterized single-active-model residency or 4B + 2B pairing with capped `n_ctx`.
6. **Global named `shm_open("/llm_buf")` for prompt/token IPC**
   * *Rejected based on Goldfish security/reliability review:* Named global `/dev/shmem` objects leak on client `SIGKILL` and expose cross-client memory. Must be replaced in `/egm:egm-draft` by either PID-scoped anonymous `shm_create_handle()` or `MsgSend`/`iofunc_notify` streaming without shared memory.

---

## Key Decisions & Staging for Next Steps

Before entering `/egm:egm-draft` (or as the first architectural gates inside `/egm:egm-draft` Step 3), the author needs to lock down these open decisions surfaced by the Goldfish review:

1. **Day-1 Hardware & Differentiation Gate (`bcm2711-rpi4` vs. `rpi5`, `apk` `SIGILL` test):**
   * Obtain and flash the QNX 8.0 `bcm2711-rpi4` QSTI/BSP (replacing the currently local `rpi5`-only image), verify 8 GB RAM visibility, and test `repo.oss.qnx.com/8.0.3/extra`'s `llama.cpp` on BCM2711. Decide the fallback rule if `bcm2711-rpi4` is blocked on Day 1 (pivot to `rpi5`) and confirm how `ports/llama.cpp/` complements `qnx-ports/build-files` PR #353.
2. **IPC Data Plane Choice (`/dev/llm`):**
   * Choose between **Option A** (POSIX `open`/`write`/`read` + `iofunc_notify` over `MsgSend`/`MsgReply`, zero `shm_open` complexity, shell-usable) vs. **Option B** (`devctl()` + PID-scoped `SHM_ANON` `shm_create_handle()` ring buffer + `MsgDeliverEvent` pulse for zero-copy streaming).
3. **Model Residency & Primary Gemma Variant:**
   * Choose between **Single-Active-Model On-Demand** (`/dev/llm/<alias>` loading Nemotron-Mini-4B or Gemma 3 4B one at a time within ~3.5 GB RSS) vs. **Dual-Resident 4B + 2B** (Nemotron-Mini-4B + Gemma 2 2B with capped `n_ctx <= 2048`), and pin the exact `llama.cpp` tag/commit SHA (`>= b12778`).
4. **`rt_watchdog` Real-Time Isolation Configuration:**
   * Lock whether the primary `< 50 µs` pass/fail metric runs with shared-core `SCHED_FIFO` preemption alone (`0x0F` all cores), CPU core pinning (`ThreadCtl(_NTO_TCTL_RUNMASK)` Core 0 RT vs Cores 1–3 LLM), or QNX Adaptive Partitioning (`aps`), and confirm running the identical `1 kHz` Linux baseline on the same Raspberry Pi 4.
