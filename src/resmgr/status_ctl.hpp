#pragma once

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cctype>
#include <string>

#ifdef __QNX__
extern "C" {
#include <sys/asinfo.h>
}
#endif

namespace neutrino_llm {

enum class InferenceState : int {
    IDLE = 0,
    LOADING = 1,
    PREFILL = 2,
    DECODING = 3,
    EVICTING = 4,
};

inline const char * inference_state_name(InferenceState st) {
    switch (st) {
        case InferenceState::IDLE:     return "idle";
        case InferenceState::LOADING:  return "loading";
        case InferenceState::PREFILL:  return "prefill";
        case InferenceState::DECODING: return "decoding";
        case InferenceState::EVICTING: return "evicting";
    }
    return "idle";
}

struct RamStats {
    uint64_t free_mb = 0;
    uint64_t total_mb = 0;
};

#ifdef __QNX__
inline int asinfo_ram_sum_cb(struct asinfo_entry * as, char *, void * data) {
    *static_cast<uint64_t *>(data) += static_cast<uint64_t>(as->end - as->start + 1);
    return 1;
}
#endif

inline RamStats query_qnx_ram_mb() {
    RamStats out{};

#ifdef __QNX__
    // Cache total physical RAM once via walk_asinfo("ram") (reports full 8,128 MB on RPi 4B,
    // whereas /memory/ram/sysram only reflects the lower ~4,000 MB typed-memory region).
    static uint64_t cached_total_mb = []() -> uint64_t {
        uint64_t total_bytes = 0;
        walk_asinfo("ram", asinfo_ram_sum_cb, &total_bytes);
        return total_bytes / (1024ULL * 1024ULL);
    }();
    out.total_mb = cached_total_mb;

    // stat("/proc") reports live total free RAM across all physical regions on QNX procnto.
    struct stat st{};
    if (stat("/proc", &st) == 0 && st.st_size > 0) {
        out.free_mb = static_cast<uint64_t>(st.st_size) / (1024ULL * 1024ULL);
        return out;
    }

    // Fallback: POSIX typed memory pool (/memory/ram/sysram).
    const int fd = posix_typed_mem_open("/memory/ram/sysram", O_RDONLY, POSIX_TYPED_MEM_ALLOCATE);
    if (fd >= 0) {
        struct posix_typed_mem_info info{};
        if (posix_typed_mem_get_info(fd, &info) == 0) {
            out.free_mb = static_cast<uint64_t>(info.posix_tmi_length) / (1024ULL * 1024ULL);
            if (out.total_mb == 0) {
                out.total_mb = static_cast<uint64_t>(info.__posix_tmi_total) / (1024ULL * 1024ULL);
            }
        }
        close(fd);
    }
#endif

    return out;
}

struct StatusSnapshotData {
    std::string active_model; // empty => JSON null
    InferenceState state = InferenceState::IDLE;
    double tokens_per_sec = 0.0;
    uint64_t free_ram_mb = 0;
    uint64_t total_ram_mb = 0;
    uint64_t worker_runmask = 0;
    int32_t max_tokens = 256;
    uint32_t n_ctx = 2048;
    size_t queue_depth = 0;
    uint64_t total_requests = 0;
    uint64_t aborted_requests = 0;
};

inline std::string format_status_json(const StatusSnapshotData & s) {
    char buf[768];
    const std::string model_field =
        s.active_model.empty() ? "null" : ("\"" + s.active_model + "\"");
    snprintf(buf, sizeof(buf),
             "{\"active_model\":%s,\"inference_state\":\"%s\",\"tokens_per_sec\":%.2f,"
             "\"free_ram_mb\":%" PRIu64 ",\"total_ram_mb\":%" PRIu64 ","
             "\"worker_runmask\":\"0x%" PRIx64 "\",\"max_tokens\":%" PRId32 ","
             "\"n_ctx\":%" PRIu32 ",\"queue_depth\":%zu,"
             "\"total_requests\":%" PRIu64 ",\"aborted_requests\":%" PRIu64 "}\n",
             model_field.c_str(),
             inference_state_name(s.state),
             s.tokens_per_sec,
             s.free_ram_mb,
             s.total_ram_mb,
             s.worker_runmask,
             s.max_tokens,
             s.n_ctx,
             s.queue_depth,
             s.total_requests,
             s.aborted_requests);
    return std::string(buf);
}

enum class CtlAction {
    INVALID,
    ABORT,
    EVICT,
    PRELOAD,
    SET_MAX_TOKENS,
};

struct CtlCommand {
    CtlAction action = CtlAction::INVALID;
    std::string arg;
    int32_t int_val = 0;
    int err_code = EINVAL;
};

inline std::string trim_whitespace(const std::string & in) {
    size_t b = 0;
    while (b < in.size() && std::isspace(static_cast<unsigned char>(in[b]))) {
        ++b;
    }
    size_t e = in.size();
    while (e > b && std::isspace(static_cast<unsigned char>(in[e - 1]))) {
        --e;
    }
    return in.substr(b, e - b);
}

inline CtlCommand parse_ctl_command(const std::string & raw, uint32_t n_ctx) {
    CtlCommand cmd{};
    const std::string line = trim_whitespace(raw);
    if (line.empty()) {
        cmd.err_code = EINVAL;
        return cmd;
    }

    if (line == "abort") {
        cmd.action = CtlAction::ABORT;
        cmd.err_code = EOK;
        return cmd;
    }

    if (line == "evict") {
        cmd.action = CtlAction::EVICT;
        cmd.err_code = EOK;
        return cmd;
    }

    const std::string preload_prefix = "preload ";
    if (line.rfind(preload_prefix, 0) == 0) {
        const std::string target = trim_whitespace(line.substr(preload_prefix.size()));
        if (target.empty()) {
            cmd.err_code = EINVAL;
            return cmd;
        }
        cmd.action = CtlAction::PRELOAD;
        cmd.arg = target;
        cmd.err_code = EOK;
        return cmd;
    }

    const std::string max_tok_prefix = "max_tokens=";
    if (line.rfind(max_tok_prefix, 0) == 0) {
        const std::string val_str = trim_whitespace(line.substr(max_tok_prefix.size()));
        if (val_str.empty()) {
            cmd.err_code = EINVAL;
            return cmd;
        }
        char * endp = nullptr;
        errno = 0;
        const long parsed = strtol(val_str.c_str(), &endp, 10);
        if (errno != 0 || endp == val_str.c_str() || *endp != '\0') {
            cmd.err_code = EINVAL;
            return cmd;
        }
        const long max_allowed = (n_ctx > 1U) ? static_cast<long>(n_ctx - 1U) : 1L;
        if (parsed < 1L || parsed > max_allowed) {
            cmd.err_code = ERANGE;
            return cmd;
        }
        cmd.action = CtlAction::SET_MAX_TOKENS;
        cmd.int_val = static_cast<int32_t>(parsed);
        cmd.err_code = EOK;
        return cmd;
    }

    cmd.err_code = EINVAL;
    return cmd;
}

} // namespace neutrino_llm
