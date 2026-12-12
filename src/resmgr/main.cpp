#ifndef _QNX_SOURCE
#define _QNX_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/resmgr.h>
#include <sys/slog2.h>
#include <sys/syspage.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "ggml-cpu.h"
#include "json_grammar.hpp"
#include "llama.h"
#include "status_ctl.hpp"

namespace {

using neutrino_llm::CtlAction;
using neutrino_llm::CtlCommand;
using neutrino_llm::InferenceState;
using neutrino_llm::RamStats;
using neutrino_llm::StatusSnapshotData;

constexpr size_t kMaxPromptBytes = 32 * 1024;
constexpr size_t kMaxCtlBytes = 256;
constexpr uint32_t kDefaultCtx = 2048;
constexpr int32_t kDefaultMaxTokens = 256;
constexpr int32_t kDefaultThreads = 3;
// Segmented micro-batch size bounds per-node ggml abort latency during prompt prefill.
constexpr int32_t kBatchSize = 64;

slog2_buffer_t g_slog_handle = nullptr;

void log_msg(uint8_t severity, const char * fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (g_slog_handle != nullptr) {
        slog2f(g_slog_handle, 0, severity, "%s", buf);
    }
    fprintf(stderr, "[neutrino-llm-resmgr] %s\n", buf);
}

bool pin_thread_runmask(uint64_t mask_bits) {
    if (mask_bits == 0) {
        return true;
    }
    const int num_cpus = _syspage_ptr->num_cpu;
    if (num_cpus <= 0) {
        log_msg(SLOG2_ERROR, "Invalid _syspage_ptr->num_cpu=%d", num_cpus);
        return false;
    }

    const int rsize = RMSK_SIZE(num_cpus);
    const size_t total_bytes =
        sizeof(struct _thread_runmask) + 2U * static_cast<size_t>(rsize) * sizeof(unsigned);
    std::vector<uint8_t> buf(total_bytes, 0);

    auto * rmask = reinterpret_cast<struct _thread_runmask *>(buf.data());
    rmask->size = rsize;

    unsigned * runp = reinterpret_cast<unsigned *>(rmask + 1);
    unsigned * inheritp = runp + rsize;

    int first_cpu = -1;
    int cpu_count = 0;
    const int max_bits = std::min(num_cpus, 64);
    for (int cpu = 0; cpu < max_bits; ++cpu) {
        if ((mask_bits & (1ULL << cpu)) != 0ULL) {
            RMSK_SET(cpu, runp);
            RMSK_SET(cpu, inheritp);
            if (first_cpu < 0) {
                first_cpu = cpu;
            }
            ++cpu_count;
        }
    }

    if (cpu_count == 0) {
        log_msg(SLOG2_ERROR, "Runmask 0x%" PRIx64 " selects 0 valid CPUs (num_cpu=%d)",
                mask_bits, num_cpus);
        return false;
    }

    if (ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT, rmask) == -1) {
        if (errno == EINVAL && cpu_count > 1) {
            // Try direct _NTO_TCTL_RUNMASK with the full multi-core mask (e.g. 0x07, Cores 0-2).
            if (ThreadCtl(_NTO_TCTL_RUNMASK, reinterpret_cast<void *>(static_cast<uintptr_t>(mask_bits))) != -1) {
                log_msg(SLOG2_INFO,
                        "Pinned thread to full multi-core runmask 0x%" PRIx64 " via _NTO_TCTL_RUNMASK (num_cpu=%d)",
                        mask_bits, num_cpus);
                return true;
            }
            // Final fallback: pin only this thread (without single-CPU inherit) so ggml_threadpool
            // strict_cpu can still distribute workers 1:1 across all CPUs in mask_bits.
            if (ThreadCtl(_NTO_TCTL_RUNMASK, reinterpret_cast<void *>(static_cast<uintptr_t>(1ULL << first_cpu))) != -1) {
                log_msg(SLOG2_INFO,
                        "Pinned dispatch/worker thread to CPU %d (non-inherited fallback from mask=0x%" PRIx64
                        ", num_cpu=%d)",
                        first_cpu, mask_bits, num_cpus);
                return true;
            }
        }
        log_msg(SLOG2_ERROR,
                "ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT, mask=0x%" PRIx64 ") failed: %s",
                mask_bits, strerror(errno));
        return false;
    }

    log_msg(SLOG2_INFO, "Pinned thread (with inherit) to CPU runmask 0x%" PRIx64 " (num_cpu=%d)",
            mask_bits, num_cpus);
    return true;
}

size_t utf8_complete_prefix_len(const std::string & buf) {
    if (buf.empty()) {
        return 0;
    }
    const size_t n = buf.size();
    size_t i = n;
    size_t cont = 0;
    while (i > 0 && cont < 4) {
        const unsigned char c = static_cast<unsigned char>(buf[i - 1]);
        if ((c & 0xC0u) == 0x80u) {
            --i;
            ++cont;
            continue;
        }
        size_t expected = 1;
        if ((c & 0x80u) == 0x00u) {
            expected = 1;
        } else if ((c & 0xE0u) == 0xC0u) {
            expected = 2;
        } else if ((c & 0xF0u) == 0xE0u) {
            expected = 3;
        } else if ((c & 0xF8u) == 0xF0u) {
            expected = 4;
        } else {
            return n;
        }
        const size_t available = n - (i - 1);
        if (available < expected) {
            return i - 1;
        }
        return n;
    }
    return n;
}

enum class DeviceKind {
    MODEL,
    STATUS,
    CTL,
};

struct BlockedReader {
    rcvid_t rcvid = -1;
    iofunc_ocb_t * ocb = nullptr;
    size_t max_bytes = 0;
};

struct PendingReply {
    rcvid_t rcvid = -1;
    bool is_error = false;
    int err_code = 0;
    std::string data;
};

struct LlmDevice {
    DeviceKind kind = DeviceKind::MODEL;
    bool enforce_json = false;
    std::string mount_path;
    std::string alias;
    std::string model_key;
    std::string model_path;
    iofunc_attr_t attr{};
    iofunc_notify_t notify[3]{};
    int resmgr_id = -1;

    // Device-level prompt/response state persists across OCB open/close for echo > dev && cat dev.
    std::string pending_prompt;
    std::string out_ready;
    std::string out_utf8_tail;
    bool generation_active = false;
    bool generation_queued = false;
    bool generation_done = true;
    uint64_t active_job_id = 0;
    std::vector<BlockedReader> blocked_readers;
};

struct WorkerJob {
    enum class Type {
        INFER,
        PRELOAD,
        EVICT,
    };
    Type type = Type::INFER;
    LlmDevice * dev = nullptr;
    uint64_t job_id = 0;
};

struct DaemonState {
    // Strict global lock order: dev->attr (iofunc_attr_lock) -> g_state.mu -> atomics.
    std::mutex mu;
    std::condition_variable cv;
    std::deque<WorkerJob> job_queue;
    std::unordered_map<int, LlmDevice *> id_to_dev;
    std::unordered_map<iofunc_attr_t *, LlmDevice *> attr_to_dev;
    std::unordered_map<std::string, LlmDevice *> alias_to_dev;
    std::unordered_map<iofunc_ocb_t *, std::string> status_snapshots;

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> next_job_id{1};
    std::atomic<uint64_t> active_job_id{0};
    std::atomic<uint64_t> abort_up_to_job_id{0};
    std::atomic<uint64_t> total_requests{0};
    std::atomic<uint64_t> aborted_requests{0};
    std::atomic<int> inference_state{static_cast<int>(InferenceState::IDLE)};
    std::atomic<int32_t> max_tokens{kDefaultMaxTokens};
    double last_tokens_per_sec = 0.0; // Guarded by g_state.mu

    // Single-Active-Model On-Demand state (active_model_key synced under g_state.mu for /dev/llm/status).
    std::string active_model_key;
    llama_model * active_model = nullptr;
    llama_context * active_ctx = nullptr;
    ggml_threadpool_t active_threadpool = nullptr;
    llama_sampler * active_json_sampler = nullptr;

    uint32_t n_ctx = kDefaultCtx;
    int32_t n_threads = kDefaultThreads;
    uint64_t worker_runmask = 0x0eULL; // Cores 1-3 default (Core 0 reserved for RT).

    resmgr_connect_funcs_t connect_funcs{};
    resmgr_io_funcs_t io_funcs{};
    dispatch_t * dpp = nullptr;
};

DaemonState g_state;

bool qnx_ggml_abort_cb(void *) {
    if (g_state.stop.load(std::memory_order_acquire)) {
        return true;
    }
    const uint64_t cur = g_state.active_job_id.load(std::memory_order_acquire);
    if (cur == 0) {
        return false;
    }
    return g_state.abort_up_to_job_id.load(std::memory_order_acquire) >= cur;
}

bool qnx_load_progress_cb(float, void *) {
    return !qnx_ggml_abort_cb(nullptr);
}

void dispatch_pending_replies(const std::vector<PendingReply> & replies) {
    for (const auto & r : replies) {
        if (r.is_error) {
            MsgError(r.rcvid, r.err_code);
        } else if (!r.data.empty()) {
            MsgReply(r.rcvid, static_cast<int>(r.data.size()), r.data.data(), r.data.size());
        } else {
            MsgReply(r.rcvid, 0, nullptr, 0);
        }
    }
}

void collect_ready_replies_locked(LlmDevice * dev, std::vector<PendingReply> & replies) {
    while (!dev->blocked_readers.empty()) {
        const bool has_bytes = !dev->out_ready.empty();
        const bool at_eof =
            !has_bytes && dev->generation_done && !dev->generation_active && !dev->generation_queued;
        if (!has_bytes && !at_eof) {
            break;
        }

        BlockedReader br = dev->blocked_readers.front();
        dev->blocked_readers.erase(dev->blocked_readers.begin());

        PendingReply pr;
        pr.rcvid = br.rcvid;
        if (has_bytes) {
            const size_t to_send = std::min(br.max_bytes, dev->out_ready.size());
            pr.data.assign(dev->out_ready.data(), to_send);
            dev->out_ready.erase(0, to_send);
        }
        replies.push_back(std::move(pr));
    }
}

LlmDevice * resolve_device_locked(resmgr_context_t * ctp, iofunc_ocb_t * ocb) {
    if (ocb != nullptr && ocb->attr != nullptr) {
        auto it = g_state.attr_to_dev.find(ocb->attr);
        if (it != g_state.attr_to_dev.end()) {
            return it->second;
        }
    }
    if (ctp != nullptr) {
        auto it = g_state.id_to_dev.find(ctp->id);
        if (it != g_state.id_to_dev.end()) {
            return it->second;
        }
    }
    return nullptr;
}

void unload_active_model() {
    g_state.inference_state.store(static_cast<int>(InferenceState::EVICTING),
                                  std::memory_order_release);
    if (g_state.active_json_sampler != nullptr) {
        llama_sampler_free(g_state.active_json_sampler);
        g_state.active_json_sampler = nullptr;
    }
    if (g_state.active_ctx != nullptr) {
        llama_detach_threadpool(g_state.active_ctx);
        llama_free(g_state.active_ctx);
        g_state.active_ctx = nullptr;
    }
    if (g_state.active_threadpool != nullptr) {
        ggml_threadpool_free(g_state.active_threadpool);
        g_state.active_threadpool = nullptr;
    }
    if (g_state.active_model != nullptr) {
        llama_model_free(g_state.active_model);
        g_state.active_model = nullptr;
    }

    std::string prev_key;
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        prev_key = std::move(g_state.active_model_key);
        g_state.active_model_key.clear();
    }
    if (!prev_key.empty()) {
        log_msg(SLOG2_INFO, "Evicted active model '%s' to preserve 8 GB RAM budget",
                prev_key.c_str());
    }
    g_state.inference_state.store(static_cast<int>(InferenceState::IDLE),
                                  std::memory_order_release);
}

bool ensure_model_loaded(const LlmDevice * dev) {
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        if (g_state.active_model_key == dev->model_key &&
            g_state.active_model != nullptr &&
            g_state.active_ctx != nullptr) {
            llama_memory_clear(llama_get_memory(g_state.active_ctx), true);
            return true;
        }
    }

    // Single-Active-Model On-Demand: free previous model before loading the next.
    unload_active_model();

    if (dev->model_path.empty()) {
        log_msg(SLOG2_ERROR, "No GGUF model path configured for %s", dev->mount_path.c_str());
        return false;
    }

    g_state.inference_state.store(static_cast<int>(InferenceState::LOADING),
                                  std::memory_order_release);
    log_msg(SLOG2_INFO, "Loading model '%s' from %s (load_mode=NONE, n_ctx=%u, n_ubatch=%d, threads=%d)...",
            dev->model_key.c_str(), dev->model_path.c_str(), g_state.n_ctx, kBatchSize, g_state.n_threads);

    llama_model_params mparams = llama_model_default_params();
    mparams.n_gpu_layers = 0;
    mparams.load_mode = LLAMA_LOAD_MODE_NONE; // Equivalent to --no-mmap: avoids SD page-fault jitter.
    mparams.progress_callback = qnx_load_progress_cb;
    mparams.progress_callback_user_data = nullptr;

    llama_model * model = llama_model_load_from_file(dev->model_path.c_str(), mparams);
    if (model == nullptr) {
        log_msg(SLOG2_ERROR, "Failed or aborted loading GGUF model: %s", dev->model_path.c_str());
        g_state.inference_state.store(static_cast<int>(InferenceState::IDLE),
                                      std::memory_order_release);
        return false;
    }

    llama_context_params cparams = llama_context_default_params();
    cparams.n_ctx = g_state.n_ctx;
    cparams.n_batch = kBatchSize;
    cparams.n_ubatch = kBatchSize;
    cparams.n_threads = g_state.n_threads;
    cparams.n_threads_batch = g_state.n_threads;
    cparams.abort_callback = qnx_ggml_abort_cb;
    cparams.abort_callback_data = nullptr;

    llama_context * ctx = llama_init_from_model(model, cparams);
    if (ctx == nullptr) {
        log_msg(SLOG2_ERROR, "Failed to create llama_context for %s", dev->model_key.c_str());
        llama_model_free(model);
        g_state.inference_state.store(static_cast<int>(InferenceState::IDLE),
                                      std::memory_order_release);
        return false;
    }

    llama_set_abort_callback(ctx, qnx_ggml_abort_cb, nullptr);

    ggml_threadpool_params tpp = ggml_threadpool_params_default(g_state.n_threads);
    if (g_state.worker_runmask != 0ULL) {
        const int num_cpus = std::min(static_cast<int>(_syspage_ptr->num_cpu), GGML_MAX_N_THREADS);
        int enabled_cpus = 0;
        for (int cpu = 0; cpu < std::min(num_cpus, 64); ++cpu) {
            if ((g_state.worker_runmask & (1ULL << cpu)) != 0ULL) {
                tpp.cpumask[cpu] = true;
                ++enabled_cpus;
            }
        }
        if (enabled_cpus > 0 && enabled_cpus < num_cpus) {
            tpp.strict_cpu = true;
        }
    }
    ggml_threadpool_t tp = ggml_threadpool_new(&tpp);
    if (tp != nullptr) {
        llama_attach_threadpool(ctx, tp, tp);
        log_msg(SLOG2_INFO, "Attached %d-thread ggml_threadpool (strict_cpu=%s, runmask=0x%" PRIx64 ")",
                g_state.n_threads, tpp.strict_cpu ? "true" : "false", g_state.worker_runmask);
    } else {
        log_msg(SLOG2_WARNING, "ggml_threadpool_new failed; using default disposable threadpool");
    }

    g_state.active_model = model;
    g_state.active_ctx = ctx;
    g_state.active_threadpool = tp;
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        g_state.active_model_key = dev->model_key;
    }
    g_state.inference_state.store(static_cast<int>(InferenceState::IDLE),
                                  std::memory_order_release);
    log_msg(SLOG2_INFO, "Model '%s' ready on %s", dev->model_key.c_str(), dev->mount_path.c_str());
    return true;
}

// Strictly follows lock order: dev->attr -> g_state.mu; replies sent outside all locks.
void emit_device_bytes(LlmDevice * dev, const char * data, size_t len, bool flush_tail) {
    std::vector<PendingReply> replies;
    iofunc_attr_lock(&dev->attr);
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        if (len > 0) {
            dev->out_utf8_tail.append(data, len);
        }
        const size_t ready_len =
            flush_tail ? dev->out_utf8_tail.size() : utf8_complete_prefix_len(dev->out_utf8_tail);
        if (ready_len > 0) {
            dev->out_ready.append(dev->out_utf8_tail, 0, ready_len);
            dev->out_utf8_tail.erase(0, ready_len);
        }
        if (!dev->out_ready.empty()) {
            collect_ready_replies_locked(dev, replies);
            if (IOFUNC_NOTIFY_INPUT_CHECK(dev->notify, 1, 0)) {
                iofunc_notify_trigger(dev->notify, 1, IOFUNC_NOTIFY_INPUT);
            }
        }
    }
    iofunc_attr_unlock(&dev->attr);
    dispatch_pending_replies(replies);
}

// Strictly follows lock order: dev->attr -> g_state.mu; replies sent outside all locks.
void finish_device_generation(LlmDevice * dev, const char * err_msg) {
    std::vector<PendingReply> replies;
    iofunc_attr_lock(&dev->attr);
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        if (err_msg != nullptr) {
            dev->out_ready.append(err_msg);
        }
        if (!dev->out_utf8_tail.empty()) {
            dev->out_ready.append(dev->out_utf8_tail);
            dev->out_utf8_tail.clear();
        }
        dev->generation_active = false;
        dev->active_job_id = 0;
        dev->generation_done = !dev->generation_queued;
        collect_ready_replies_locked(dev, replies);
        if (IOFUNC_NOTIFY_INPUT_CHECK(dev->notify, 1, 0)) {
            iofunc_notify_trigger(dev->notify, 1, IOFUNC_NOTIFY_INPUT);
        }
    }
    iofunc_attr_unlock(&dev->attr);
    dispatch_pending_replies(replies);
}

double monotonic_now_sec() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

void run_inference_job(LlmDevice * dev, uint64_t job_id) {
    std::string prompt;
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        if (dev == nullptr) {
            return;
        }
        prompt = std::move(dev->pending_prompt);
        dev->pending_prompt.clear();
        dev->out_ready.clear();
        dev->out_utf8_tail.clear();
        dev->generation_queued = false;
        dev->generation_active = true;
        dev->generation_done = false;
        dev->active_job_id = job_id;
    }

    g_state.active_job_id.store(job_id, std::memory_order_release);
    g_state.total_requests.fetch_add(1, std::memory_order_relaxed);

    auto cleanup_job_state = [&]() {
        g_state.active_job_id.store(0, std::memory_order_release);
        g_state.inference_state.store(static_cast<int>(InferenceState::IDLE),
                                      std::memory_order_release);
    };

    auto format_err = [&](const char * plain_msg, const char * json_code) -> std::string {
        return dev->enforce_json ? neutrino_llm::format_json_error(json_code) : std::string(plain_msg);
    };

    if (qnx_ggml_abort_cb(nullptr)) {
        g_state.aborted_requests.fetch_add(1, std::memory_order_relaxed);
        cleanup_job_state();
        const std::string msg = format_err("[aborted]\n", "aborted");
        finish_device_generation(dev, msg.c_str());
        return;
    }

    if (prompt.empty()) {
        cleanup_job_state();
        finish_device_generation(dev, nullptr);
        return;
    }

    if (!ensure_model_loaded(dev)) {
        const bool was_aborted = qnx_ggml_abort_cb(nullptr);
        if (was_aborted) {
            g_state.aborted_requests.fetch_add(1, std::memory_order_relaxed);
        }
        cleanup_job_state();
        const std::string msg = was_aborted ? format_err("[aborted]\n", "aborted")
                                            : format_err("[error: failed to load model]\n", "model_load_failed");
        finish_device_generation(dev, msg.c_str());
        return;
    }

    const llama_vocab * vocab = llama_model_get_vocab(g_state.active_model);
    std::vector<llama_token> tokens(prompt.size() + 16);
    int32_t n_prompt = llama_tokenize(
        vocab, prompt.data(), static_cast<int32_t>(prompt.size()),
        tokens.data(), static_cast<int32_t>(tokens.size()), true, true);
    if (n_prompt < 0) {
        tokens.resize(static_cast<size_t>(-n_prompt));
        n_prompt = llama_tokenize(
            vocab, prompt.data(), static_cast<int32_t>(prompt.size()),
            tokens.data(), static_cast<int32_t>(tokens.size()), true, true);
    }
    if (n_prompt <= 0) {
        cleanup_job_state();
        const std::string msg =
            format_err("[error: empty or invalid prompt tokenization]\n", "tokenization_failed");
        finish_device_generation(dev, msg.c_str());
        return;
    }
    tokens.resize(static_cast<size_t>(n_prompt));

    llama_batch_ext * batch = llama_batch_ext_init(g_state.active_ctx);
    if (batch == nullptr) {
        cleanup_job_state();
        const std::string msg = format_err("[error: failed to allocate llama_batch_ext]\n", "batch_alloc_failed");
        finish_device_generation(dev, msg.c_str());
        return;
    }

    llama_sampler * sampler = nullptr;
    bool owns_sampler = false;
    if (dev->enforce_json) {
        // Lazily initialize and cache the grammar sampler chain per loaded model to avoid
        // rescanning the full vocabulary on every request. Grammar MUST be first in chain.
        if (g_state.active_json_sampler == nullptr) {
            llama_sampler * grm =
                llama_sampler_init_grammar(vocab, neutrino_llm::kControlJsonGrammar, "root");
            if (grm == nullptr) {
                llama_batch_ext_free(batch);
                cleanup_job_state();
                const std::string msg = format_err("[error: grammar init failed]\n", "grammar_init_failed");
                finish_device_generation(dev, msg.c_str());
                return;
            }
            llama_sampler * chain = llama_sampler_chain_init(llama_sampler_chain_default_params());
            llama_sampler_chain_add(chain, grm);
            llama_sampler_chain_add(chain, llama_sampler_init_temp(0.2f));
            llama_sampler_chain_add(chain, llama_sampler_init_top_p(0.95f, 1));
            llama_sampler_chain_add(chain, llama_sampler_init_dist(42));
            g_state.active_json_sampler = chain;
        }
        llama_sampler_reset(g_state.active_json_sampler);
        sampler = g_state.active_json_sampler;
    } else {
        sampler = llama_sampler_chain_init(llama_sampler_chain_default_params());
        llama_sampler_chain_add(sampler, llama_sampler_init_temp(0.7f));
        llama_sampler_chain_add(sampler, llama_sampler_init_top_p(0.95f, 1));
        llama_sampler_chain_add(sampler, llama_sampler_init_dist(42));
        owns_sampler = true;
    }

    auto free_local_sampler = [&]() {
        if (owns_sampler && sampler != nullptr) {
            llama_sampler_free(sampler);
            sampler = nullptr;
        }
    };

    g_state.inference_state.store(static_cast<int>(InferenceState::PREFILL),
                                  std::memory_order_release);

    llama_pos cur_pos = 0;
    for (int32_t offset = 0; offset < n_prompt; offset += kBatchSize) {
        const int32_t chunk_len = std::min(kBatchSize, n_prompt - offset);
        llama_batch_ext_clear(batch);
        for (int32_t i = 0; i < chunk_len; ++i) {
            const int32_t idx =
                llama_batch_ext_add_token(batch, 0, tokens[static_cast<size_t>(offset + i)]);
            const llama_pos pos = cur_pos + i;
            llama_batch_ext_set_pos(batch, idx, &pos);
        }
        if (offset + chunk_len == n_prompt) {
            llama_batch_ext_set_output_logits(batch, chunk_len - 1, true);
        }
        const int32_t rc = llama_process(g_state.active_ctx, LLAMA_PROCESS_TYPE_DECODE, batch);
        if (rc != 0) {
            free_local_sampler();
            llama_batch_ext_free(batch);
            llama_memory_clear(llama_get_memory(g_state.active_ctx), true);
            const bool aborted = (rc == 2) || qnx_ggml_abort_cb(nullptr);
            if (aborted) {
                g_state.aborted_requests.fetch_add(1, std::memory_order_relaxed);
            }
            cleanup_job_state();
            const std::string msg = aborted ? format_err("[aborted]\n", "aborted")
                                            : format_err("[error: prompt decode failed]\n", "decode_failed");
            finish_device_generation(dev, msg.c_str());
            return;
        }
        cur_pos += chunk_len;
    }

    g_state.inference_state.store(static_cast<int>(InferenceState::DECODING),
                                  std::memory_order_release);
    const double t_decode_start = monotonic_now_sec();
    int32_t generated_tokens = 0;
    bool was_aborted = false;
    bool sampler_error = false;
    neutrino_llm::JsonBraceTracker json_tracker{};

    const int32_t max_tok = g_state.max_tokens.load(std::memory_order_acquire);
    for (int32_t step = 0; step < max_tok; ++step) {
        if (qnx_ggml_abort_cb(nullptr)) {
            was_aborted = true;
            break;
        }

        llama_token tok = LLAMA_TOKEN_NULL;
        try {
            tok = llama_sampler_sample(sampler, g_state.active_ctx, -1);
        } catch (const std::exception & e) {
            log_msg(SLOG2_ERROR, "llama_sampler_sample exception on %s: %s",
                    dev->mount_path.c_str(), e.what());
            sampler_error = true;
            break;
        }
        if (llama_vocab_is_eog(vocab, tok)) {
            break;
        }

        char piece[256];
        const bool emit_special = !dev->enforce_json;
        const int32_t n_bytes = llama_token_to_piece(vocab, tok, piece, sizeof(piece), 0, emit_special);
        bool json_complete = false;
        if (n_bytes > 0) {
            size_t emit_len = static_cast<size_t>(n_bytes);
            if (dev->enforce_json) {
                emit_len = json_tracker.feed(piece, emit_len, json_complete);
            }
            if (emit_len > 0) {
                emit_device_bytes(dev, piece, emit_len, false);
            }
        }
        ++generated_tokens;

        if (json_complete) {
            break;
        }

        llama_batch_ext_clear(batch);
        const int32_t idx = llama_batch_ext_add_token(batch, 0, tok);
        llama_batch_ext_set_pos(batch, idx, &cur_pos);
        llama_batch_ext_set_output_logits(batch, idx, true);
        ++cur_pos;

        const int32_t rc = llama_process(g_state.active_ctx, LLAMA_PROCESS_TYPE_DECODE, batch);
        if (rc != 0) {
            if (rc == 2 || qnx_ggml_abort_cb(nullptr)) {
                was_aborted = true;
            }
            break;
        }
    }

    const double elapsed = monotonic_now_sec() - t_decode_start;
    if (generated_tokens > 0 && elapsed > 1e-6) {
        std::lock_guard<std::mutex> lk(g_state.mu);
        g_state.last_tokens_per_sec = static_cast<double>(generated_tokens) / elapsed;
    }

    free_local_sampler();
    llama_batch_ext_free(batch);

    if (sampler_error) {
        llama_memory_clear(llama_get_memory(g_state.active_ctx), true);
        cleanup_job_state();
        const std::string msg = format_err("\n[error: sampler exception]\n", "sampler_exception");
        finish_device_generation(dev, msg.c_str());
        return;
    }

    if (was_aborted) {
        llama_memory_clear(llama_get_memory(g_state.active_ctx), true);
        g_state.aborted_requests.fetch_add(1, std::memory_order_relaxed);
        cleanup_job_state();
        const std::string msg = format_err("\n[aborted]\n", "aborted");
        finish_device_generation(dev, msg.c_str());
        return;
    }

    cleanup_job_state();
    emit_device_bytes(dev, "\n", 1, true);
    finish_device_generation(dev, nullptr);
}

void worker_thread_main() {
    struct sched_param sp{};
    sp.sched_priority = 10;
    pthread_setschedparam(pthread_self(), SCHED_RR, &sp);

    pin_thread_runmask(g_state.worker_runmask);

    while (!g_state.stop.load(std::memory_order_acquire)) {
        WorkerJob job{};
        {
            std::unique_lock<std::mutex> lk(g_state.mu);
            g_state.cv.wait_for(lk, std::chrono::milliseconds(100), [] {
                return g_state.stop.load(std::memory_order_acquire) || !g_state.job_queue.empty();
            });
            if (g_state.stop.load(std::memory_order_acquire)) {
                break;
            }
            if (g_state.job_queue.empty()) {
                continue;
            }
            job = g_state.job_queue.front();
            g_state.job_queue.pop_front();
        }

        switch (job.type) {
            case WorkerJob::Type::INFER:
                run_inference_job(job.dev, job.job_id);
                break;
            case WorkerJob::Type::PRELOAD:
                if (job.dev != nullptr) {
                    g_state.active_job_id.store(job.job_id, std::memory_order_release);
                    ensure_model_loaded(job.dev);
                    g_state.active_job_id.store(0, std::memory_order_release);
                }
                break;
            case WorkerJob::Type::EVICT:
                unload_active_model();
                break;
        }
    }

    unload_active_model();
}

std::string build_status_snapshot() {
    const RamStats ram = neutrino_llm::query_qnx_ram_mb();
    StatusSnapshotData snap{};
    snap.free_ram_mb = ram.free_mb;
    snap.total_ram_mb = ram.total_mb;
    snap.worker_runmask = g_state.worker_runmask;
    snap.max_tokens = g_state.max_tokens.load(std::memory_order_acquire);
    snap.n_ctx = g_state.n_ctx;
    snap.total_requests = g_state.total_requests.load(std::memory_order_acquire);
    snap.aborted_requests = g_state.aborted_requests.load(std::memory_order_acquire);
    snap.state = static_cast<InferenceState>(
        g_state.inference_state.load(std::memory_order_acquire));
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        snap.active_model = g_state.active_model_key;
        snap.tokens_per_sec = g_state.last_tokens_per_sec;
        snap.queue_depth = g_state.job_queue.size();
    }
    return neutrino_llm::format_status_json(snap);
}

int io_open_cb(resmgr_context_t * ctp, io_open_t * msg, RESMGR_HANDLE_T * handle, void * extra) {
    LlmDevice * dev = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        auto it = g_state.attr_to_dev.find(handle);
        if (it != g_state.attr_to_dev.end()) {
            dev = it->second;
        }
    }
    if (dev != nullptr && dev->kind == DeviceKind::STATUS &&
        (msg->connect.ioflag & _IO_FLAG_WR) != 0) {
        return EROFS;
    }
    return iofunc_open_default(ctp, msg, handle, extra);
}

int handle_ctl_write(const std::string & payload) {
    const CtlCommand cmd = neutrino_llm::parse_ctl_command(payload, g_state.n_ctx);
    if (cmd.action == CtlAction::INVALID) {
        return cmd.err_code;
    }

    if (cmd.action == CtlAction::SET_MAX_TOKENS) {
        g_state.max_tokens.store(cmd.int_val, std::memory_order_release);
        log_msg(SLOG2_INFO, "/dev/llm/ctl: max_tokens set to %" PRId32, cmd.int_val);
        return EOK;
    }

    if (cmd.action == CtlAction::ABORT) {
        // Control-plane abort (< 100 us): latch atomic epoch and unblock waiting readers immediately.
        const uint64_t cur = g_state.active_job_id.load(std::memory_order_acquire);
        if (cur != 0) {
            uint64_t prev = g_state.abort_up_to_job_id.load(std::memory_order_acquire);
            while (prev < cur && !g_state.abort_up_to_job_id.compare_exchange_weak(
                                     prev, cur, std::memory_order_acq_rel)) {
            }
        }

        std::vector<PendingReply> replies;
        {
            std::lock_guard<std::mutex> lk(g_state.mu);
            for (auto it = g_state.job_queue.begin(); it != g_state.job_queue.end();) {
                if (it->type == WorkerJob::Type::INFER) {
                    if (it->dev != nullptr) {
                        it->dev->generation_queued = false;
                        it->dev->generation_done = !it->dev->generation_active;
                        it->dev->pending_prompt.clear();
                    }
                    it = g_state.job_queue.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto & kv : g_state.attr_to_dev) {
                LlmDevice * d = kv.second;
                if (d != nullptr && d->kind == DeviceKind::MODEL) {
                    for (const auto & br : d->blocked_readers) {
                        replies.push_back(PendingReply{br.rcvid, true, ECANCELED, {}});
                    }
                    d->blocked_readers.clear();
                }
            }
        }
        dispatch_pending_replies(replies);
        log_msg(SLOG2_INFO, "/dev/llm/ctl: abort triggered (active_job_id=%" PRIu64 ")", cur);
        return EOK;
    }

    if (cmd.action == CtlAction::EVICT) {
        const uint64_t cur = g_state.active_job_id.load(std::memory_order_acquire);
        if (cur != 0) {
            uint64_t prev = g_state.abort_up_to_job_id.load(std::memory_order_acquire);
            while (prev < cur && !g_state.abort_up_to_job_id.compare_exchange_weak(
                                     prev, cur, std::memory_order_acq_rel)) {
            }
        }
        {
            std::lock_guard<std::mutex> lk(g_state.mu);
            g_state.job_queue.push_back(WorkerJob{WorkerJob::Type::EVICT, nullptr, 0});
        }
        g_state.cv.notify_one();
        log_msg(SLOG2_INFO, "/dev/llm/ctl: queued async evict");
        return EOK;
    }

    if (cmd.action == CtlAction::PRELOAD) {
        LlmDevice * target = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_state.mu);
            auto it = g_state.alias_to_dev.find(cmd.arg);
            if (it == g_state.alias_to_dev.end() || it->second->kind != DeviceKind::MODEL) {
                return ENOENT;
            }
            target = it->second;
            if (target->model_path.empty()) {
                return ENODEV;
            }
            const uint64_t jid = g_state.next_job_id.fetch_add(1, std::memory_order_acq_rel);
            g_state.job_queue.push_back(WorkerJob{WorkerJob::Type::PRELOAD, target, jid});
        }
        g_state.cv.notify_one();
        log_msg(SLOG2_INFO, "/dev/llm/ctl: queued async preload '%s'", cmd.arg.c_str());
        return EOK;
    }

    return EINVAL;
}

int io_write_cb(resmgr_context_t * ctp, io_write_t * msg, RESMGR_OCB_T * ocb) {
    int status = iofunc_write_verify(ctp, msg, ocb, nullptr);
    if (status != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }

    LlmDevice * dev = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        dev = resolve_device_locked(ctp, ocb);
    }
    if (dev == nullptr) {
        return ENODEV;
    }
    if (dev->kind == DeviceKind::STATUS) {
        return EROFS;
    }

    const size_t nbytes = _IO_WRITE_GET_NBYTES(msg);
    const size_t max_allowed = (dev->kind == DeviceKind::CTL) ? kMaxCtlBytes : kMaxPromptBytes;
    if (nbytes > max_allowed) {
        return EMSGSIZE;
    }

    std::string chunk(nbytes, '\0');
    if (nbytes > 0) {
        const ssize_t read_rc = resmgr_msgread(ctp, &chunk[0], nbytes, sizeof(msg->i));
        if (read_rc < 0) {
            return errno;
        }
        chunk.resize(static_cast<size_t>(read_rc));
    }

    if (dev->kind == DeviceKind::CTL) {
        const int rc = handle_ctl_write(chunk);
        if (rc != EOK) {
            return rc;
        }
        _IO_SET_WRITE_NBYTES(ctp, static_cast<int>(nbytes));
        return EOK;
    }

    if (!chunk.empty()) {
        bool notify_worker = false;
        {
            std::lock_guard<std::mutex> lk(g_state.mu);
            if (dev->enforce_json && (dev->generation_active || dev->generation_queued)) {
                return EBUSY;
            }
            if (dev->generation_queued) {
                if (dev->pending_prompt.size() + chunk.size() > kMaxPromptBytes) {
                    return EMSGSIZE;
                }
                dev->pending_prompt.append(chunk);
            } else {
                if (dev->generation_active && dev->active_job_id != 0) {
                    const uint64_t cur = dev->active_job_id;
                    uint64_t prev = g_state.abort_up_to_job_id.load(std::memory_order_acquire);
                    while (prev < cur && !g_state.abort_up_to_job_id.compare_exchange_weak(
                                             prev, cur, std::memory_order_acq_rel)) {
                    }
                } else {
                    dev->out_ready.clear();
                    dev->out_utf8_tail.clear();
                }
                const uint64_t new_id = g_state.next_job_id.fetch_add(1, std::memory_order_acq_rel);
                dev->pending_prompt = std::move(chunk);
                dev->generation_done = false;
                dev->generation_queued = true;
                g_state.job_queue.push_back(WorkerJob{WorkerJob::Type::INFER, dev, new_id});
                notify_worker = true;
            }
        }
        if (notify_worker) {
            g_state.cv.notify_one();
        }
    }

    _IO_SET_WRITE_NBYTES(ctp, static_cast<int>(nbytes));
    return EOK;
}

int io_read_cb(resmgr_context_t * ctp, io_read_t * msg, RESMGR_OCB_T * ocb) {
    int status = iofunc_read_verify(ctp, msg, ocb, nullptr);
    if (status != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }

    const size_t nbytes = _IO_READ_GET_NBYTES(msg);
    if (nbytes == 0) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return EOK;
    }

    LlmDevice * dev = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        dev = resolve_device_locked(ctp, ocb);
    }
    if (dev == nullptr) {
        return ENODEV;
    }

    if (dev->kind == DeviceKind::CTL) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return EOK;
    }

    if (dev->kind == DeviceKind::STATUS) {
        std::string snap;
        bool need_snapshot = false;
        {
            std::lock_guard<std::mutex> lk(g_state.mu);
            auto it = g_state.status_snapshots.find(ocb);
            if (it == g_state.status_snapshots.end() || ocb->offset == 0) {
                need_snapshot = true;
            } else {
                snap = it->second;
            }
        }
        if (need_snapshot) {
            snap = build_status_snapshot();
            std::lock_guard<std::mutex> lk(g_state.mu);
            g_state.status_snapshots[ocb] = snap;
        }

        const size_t off = (ocb->offset >= 0) ? static_cast<size_t>(ocb->offset) : snap.size();
        if (off >= snap.size()) {
            _IO_SET_READ_NBYTES(ctp, 0);
            return EOK; // EOF
        }
        const size_t to_send = std::min(nbytes, snap.size() - off);
        ocb->offset += static_cast<off_t>(to_send);
        MsgReply(ctp->rcvid, static_cast<int>(to_send), snap.data() + off, to_send);
        return _RESMGR_NOREPLY;
    }

    const bool nonblock = (ocb->ioflag & O_NONBLOCK) != 0;

    std::string reply_data;
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        if (!dev->out_ready.empty()) {
            const size_t to_send = std::min(nbytes, dev->out_ready.size());
            reply_data.assign(dev->out_ready.data(), to_send);
            dev->out_ready.erase(0, to_send);
        } else if (dev->generation_done && !dev->generation_active && !dev->generation_queued) {
            _IO_SET_READ_NBYTES(ctp, 0);
            return EOK; // EOF
        } else if (nonblock) {
            return EAGAIN;
        } else {
            dev->blocked_readers.push_back(BlockedReader{ctp->rcvid, ocb, nbytes});
            return _RESMGR_NOREPLY;
        }
    }

    MsgReply(ctp->rcvid, static_cast<int>(reply_data.size()), reply_data.data(), reply_data.size());
    return _RESMGR_NOREPLY;
}

// Strictly enforces lock order: dev->attr -> g_state.mu (eliminating TOCTOU & AB-BA deadlock).
int io_notify_cb(resmgr_context_t * ctp, io_notify_t * msg, RESMGR_OCB_T * ocb) {
    LlmDevice * dev = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        dev = resolve_device_locked(ctp, ocb);
    }
    if (dev == nullptr) {
        return ENODEV;
    }

    iofunc_attr_lock(&dev->attr);
    int trig = (dev->kind == DeviceKind::STATUS) ? _NOTIFY_COND_INPUT : _NOTIFY_COND_OUTPUT;
    if (dev->kind == DeviceKind::MODEL) {
        std::lock_guard<std::mutex> lk(g_state.mu);
        if (!dev->out_ready.empty() ||
            (dev->generation_done && !dev->generation_active && !dev->generation_queued)) {
            trig |= _NOTIFY_COND_INPUT;
        }
    }
    const int rc = iofunc_notify(ctp, msg, dev->notify, trig, nullptr, nullptr);
    iofunc_attr_unlock(&dev->attr);
    return rc;
}

int io_unblock_cb(resmgr_context_t * ctp, io_pulse_t * msg, RESMGR_OCB_T * ocb) {
    std::vector<PendingReply> replies;
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        LlmDevice * dev = resolve_device_locked(ctp, ocb);
        if (dev != nullptr) {
            for (auto it = dev->blocked_readers.begin(); it != dev->blocked_readers.end();) {
                if (it->rcvid == ctp->rcvid) {
                    replies.push_back(PendingReply{it->rcvid, true, EINTR, {}});
                    it = dev->blocked_readers.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
    if (!replies.empty()) {
        dispatch_pending_replies(replies);
        return _RESMGR_NOREPLY;
    }
    return iofunc_unblock_default(ctp, msg, ocb);
}

void unblock_ocb_readers(resmgr_context_t * ctp, iofunc_ocb_t * ocb, LlmDevice *& out_dev) {
    std::vector<PendingReply> replies;
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        out_dev = resolve_device_locked(ctp, ocb);
        if (out_dev != nullptr) {
            for (auto it = out_dev->blocked_readers.begin(); it != out_dev->blocked_readers.end();) {
                if (it->ocb == ocb) {
                    replies.push_back(PendingReply{it->rcvid, true, EBADF, {}});
                    it = out_dev->blocked_readers.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
    dispatch_pending_replies(replies);
}

int io_close_dup_cb(resmgr_context_t * ctp, io_close_t * msg, RESMGR_OCB_T * ocb) {
    LlmDevice * dev = nullptr;
    unblock_ocb_readers(ctp, ocb, dev);
    if (dev != nullptr) {
        iofunc_attr_lock(&dev->attr);
        iofunc_notify_remove(ctp, dev->notify);
        iofunc_attr_unlock(&dev->attr);
    }
    return iofunc_close_dup_default(ctp, msg, ocb);
}

int io_close_ocb_cb(resmgr_context_t * ctp, void * reserved, RESMGR_OCB_T * ocb) {
    LlmDevice * dev = nullptr;
    unblock_ocb_readers(ctp, ocb, dev);
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        g_state.status_snapshots.erase(ocb);
    }
    if (dev != nullptr) {
        iofunc_attr_lock(&dev->attr);
        iofunc_notify_remove(ctp, dev->notify);
        iofunc_attr_unlock(&dev->attr);
    }
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}

// Async-signal-safe: only sets atomic stop flag; worker wakes via timed wait_for().
void signal_handler(int) {
    g_state.stop.store(true, std::memory_order_release);
}

void print_usage(const char * prog) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  --nemotron <path.gguf>   GGUF path mounted at /dev/llm/nemotron\n"
            "  --gemma    <path.gguf>   GGUF path mounted at /dev/llm/gemma\n"
            "  --ctx      <n>           Context length (default: %u)\n"
            "  --threads  <n>           Worker CPU threads (default: %d)\n"
            "  --max-tokens <n>         Max tokens per prompt (default: %d)\n"
            "  --runmask  <hex>         Worker CPU runmask (default: 0x0e, Cores 1-3)\n",
            prog, kDefaultCtx, kDefaultThreads, kDefaultMaxTokens);
}

} // namespace

int main(int argc, char ** argv) {
    std::string nemotron_path;
    std::string gemma_path;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--nemotron" && i + 1 < argc) {
            nemotron_path = argv[++i];
        } else if (arg == "--gemma" && i + 1 < argc) {
            gemma_path = argv[++i];
        } else if (arg == "--ctx" && i + 1 < argc) {
            g_state.n_ctx = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 10));
        } else if (arg == "--threads" && i + 1 < argc) {
            g_state.n_threads = static_cast<int32_t>(strtol(argv[++i], nullptr, 10));
        } else if (arg == "--max-tokens" && i + 1 < argc) {
            g_state.max_tokens.store(static_cast<int32_t>(strtol(argv[++i], nullptr, 10)),
                                     std::memory_order_release);
        } else if (arg == "--runmask" && i + 1 < argc) {
            g_state.worker_runmask = strtoull(argv[++i], nullptr, 0);
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown option: %s\n", arg.c_str());
            print_usage(argv[0]);
            return 1;
        }
    }

    slog2_buffer_set_config_t slog_cfg{};
    slog_cfg.num_buffers = 1;
    slog_cfg.verbosity_level = SLOG2_INFO;
    slog_cfg.buffer_set_name = "neutrino-llm";
    slog_cfg.buffer_config[0].buffer_name = "resmgr";
    slog_cfg.buffer_config[0].num_pages = 4;
    slog2_register(&slog_cfg, &g_slog_handle, 0);

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    llama_backend_init();

    // Fixed-priority channel prevents MsgSend priority inheritance while enabling unblock/disconnect pulses.
    const int chid = ChannelCreate(
        _NTO_CHF_FIXED_PRIORITY | _NTO_CHF_UNBLOCK | _NTO_CHF_DISCONNECT | _NTO_CHF_COID_DISCONNECT);
    if (chid == -1) {
        log_msg(SLOG2_ERROR, "ChannelCreate failed: %s", strerror(errno));
        return 1;
    }

    g_state.dpp = dispatch_create_channel(chid, 0);
    if (g_state.dpp == nullptr) {
        log_msg(SLOG2_ERROR, "dispatch_create_channel failed: %s", strerror(errno));
        return 1;
    }

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_state.connect_funcs,
                     _RESMGR_IO_NFUNCS, &g_state.io_funcs);
    g_state.connect_funcs.open = io_open_cb;
    g_state.io_funcs.write = io_write_cb;
    g_state.io_funcs.read = io_read_cb;
    g_state.io_funcs.notify = io_notify_cb;
    g_state.io_funcs.unblock = io_unblock_cb;
    g_state.io_funcs.close_dup = io_close_dup_cb;
    g_state.io_funcs.close_ocb = io_close_ocb_cb;

    std::vector<std::unique_ptr<LlmDevice>> devices;
    auto register_device = [&](DeviceKind kind, mode_t mode, bool enforce_json,
                               const std::string & alias, const std::string & model_key,
                               const std::string & path, const std::string & model) {
        auto dev = std::make_unique<LlmDevice>();
        dev->kind = kind;
        dev->enforce_json = enforce_json;
        dev->alias = alias;
        dev->model_key = model_key;
        dev->mount_path = path;
        dev->model_path = model;
        iofunc_attr_init(&dev->attr, S_IFCHR | mode, nullptr, nullptr);
        IOFUNC_NOTIFY_INIT(dev->notify);

        resmgr_attr_t rattr{};
        rattr.nparts_max = 1;
        rattr.msg_max_size = 4096;

        dev->resmgr_id = resmgr_attach(
            g_state.dpp, &rattr, dev->mount_path.c_str(), _FTYPE_ANY, 0,
            &g_state.connect_funcs, &g_state.io_funcs, &dev->attr);
        if (dev->resmgr_id == -1) {
            log_msg(SLOG2_ERROR, "resmgr_attach(%s) failed: %s",
                    dev->mount_path.c_str(), strerror(errno));
            return false;
        }
        g_state.id_to_dev[dev->resmgr_id] = dev.get();
        g_state.attr_to_dev[&dev->attr] = dev.get();
        g_state.alias_to_dev[dev->alias] = dev.get();
        if (kind == DeviceKind::MODEL) {
            log_msg(SLOG2_INFO, "Mounted %s (model_key=%s, path=%s)",
                    dev->mount_path.c_str(), dev->model_key.c_str(),
                    dev->model_path.empty() ? "<unset>" : dev->model_path.c_str());
        } else {
            log_msg(SLOG2_INFO, "Mounted %s (mode=0%o)", dev->mount_path.c_str(),
                    static_cast<unsigned>(mode));
        }
        devices.push_back(std::move(dev));
        return true;
    };

    if (!register_device(DeviceKind::MODEL, 0666, false, "nemotron", "nemotron", "/dev/llm/nemotron", nemotron_path) ||
        !register_device(DeviceKind::MODEL, 0666, true,  "nemotron-json", "nemotron", "/dev/llm/nemotron-json", nemotron_path) ||
        !register_device(DeviceKind::MODEL, 0666, false, "gemma", "gemma", "/dev/llm/gemma", gemma_path) ||
        !register_device(DeviceKind::MODEL, 0666, true,  "gemma-json", "gemma", "/dev/llm/gemma-json", gemma_path) ||
        !register_device(DeviceKind::STATUS, 0444, false, "status", "", "/dev/llm/status", "") ||
        !register_device(DeviceKind::CTL, 0600, false, "ctl", "", "/dev/llm/ctl", "")) {
        return 1;
    }

    // Keep the resmgr dispatch thread off Core 0 as well so RT tasks stay isolated.
    pin_thread_runmask(g_state.worker_runmask);

    std::thread worker(worker_thread_main);

    dispatch_context_t * ctp = dispatch_context_alloc(g_state.dpp);
    if (ctp == nullptr) {
        log_msg(SLOG2_ERROR, "dispatch_context_alloc failed");
        g_state.stop.store(true, std::memory_order_release);
        g_state.cv.notify_all();
        worker.join();
        return 1;
    }

    log_msg(SLOG2_INFO, "/dev/llm resource manager ready (fixed-priority channel=%d)", chid);
    while (!g_state.stop.load(std::memory_order_acquire)) {
        if (dispatch_block(ctp) == nullptr) {
            if (errno == EINTR) {
                continue;
            }
            log_msg(SLOG2_ERROR, "dispatch_block error: %s", strerror(errno));
            break;
        }
        dispatch_handler(ctp);
    }

    g_state.stop.store(true, std::memory_order_release);
    g_state.cv.notify_all();
    worker.join();

    for (auto & dev : devices) {
        if (dev->resmgr_id != -1) {
            resmgr_detach(g_state.dpp, dev->resmgr_id, _RESMGR_DETACH_ALL);
        }
    }
    dispatch_context_free(ctp);
    dispatch_destroy(g_state.dpp);
    llama_backend_free();
    return 0;
}
