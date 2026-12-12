#ifndef _QNX_SOURCE
#define _QNX_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/select.h>
#include <sys/siginfo.h>
#include <sys/syspage.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int kPulseCodeTimer = _PULSE_CODE_MINAVAIL + 1;
constexpr uint64_t kPeriodNs = 1000000ULL; // 1 kHz
constexpr size_t kWarmupTicks = 10U;
constexpr double kDefaultPassThresholdUs = 50.0;

enum class Action : uint8_t {
    STOP = 0,
    SLOW = 1,
    PROCEED = 2,
};

const char * action_name(Action a) {
    switch (a) {
        case Action::STOP:    return "STOP";
        case Action::SLOW:    return "SLOW";
        case Action::PROCEED: return "PROCEED";
    }
    return "STOP";
}

struct alignas(64) SensorFrame {
    uint64_t tick = 0;
    float obstacle_m = 5.0f;
    uint32_t zone_id = 1;
};

struct alignas(64) ControlSetpoint {
    uint64_t seq = 0;
    uint64_t updated_cycles = 0;
    Action action = Action::STOP;
    float speed = 0.0f;
    bool valid = false;
};

// Lock-free double-buffered slots (zero mutexes / zero heap allocations in the 1 kHz RT loop).
struct SharedBridge {
    SensorFrame sensor_slots[2]{};
    std::atomic<uint32_t> sensor_idx{0};

    ControlSetpoint setpoint_slots[2]{};
    std::atomic<uint32_t> setpoint_idx{0};

    std::atomic<bool> worker_ready{false};
    std::atomic<bool> stop{false};

    std::atomic<uint64_t> queries_sent{0};
    std::atomic<uint64_t> queries_ok{0};
    std::atomic<uint64_t> queries_aborted{0};
    std::atomic<uint64_t> safe_stop_ticks{0};

    // Owned exclusively by worker during the RT run; printed only after io_worker.join()
    // so SSH/io-sock stdout writes never trigger Core 0 Ethernet IRQs during measurement.
    std::vector<std::string> worker_logs;
};

SharedBridge g_bridge;

void signal_handler(int) {
    g_bridge.stop.store(true, std::memory_order_release);
}

uint64_t monotonic_now_ns() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
           static_cast<uint64_t>(ts.tv_nsec);
}

bool pin_thread_runmask(uint64_t mask_bits, const char * label) {
    const int num_cpus = _syspage_ptr->num_cpu;
    if (num_cpus <= 0) {
        fprintf(stderr, "[%s] Error: invalid num_cpu=%d\n", label, num_cpus);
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

    const int max_bits = std::min(num_cpus, 64);
    for (int cpu = 0; cpu < max_bits; ++cpu) {
        if ((mask_bits & (1ULL << cpu)) != 0ULL) {
            RMSK_SET(cpu, runp);
            RMSK_SET(cpu, inheritp);
        }
    }

    if (ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT, rmask) == -1) {
        fprintf(stderr, "[%s] Error: ThreadCtl runmask=0x%" PRIx64 " failed: %s\n",
                label, mask_bits, strerror(errno));
        return false;
    }
    printf("[%s] Pinned to CPU runmask 0x%" PRIx64 " (num_cpu=%d)\n", label, mask_bits, num_cpus);
    return true;
}

bool parse_control_json(const std::string & json, Action & out_action, float & out_speed) {
    if (json.find("\"STOP\"") != std::string::npos) {
        out_action = Action::STOP;
    } else if (json.find("\"SLOW\"") != std::string::npos) {
        out_action = Action::SLOW;
    } else if (json.find("\"PROCEED\"") != std::string::npos) {
        out_action = Action::PROCEED;
    } else {
        return false;
    }

    const size_t sp_pos = json.find("\"speed\"");
    if (sp_pos == std::string::npos) {
        return false;
    }
    const size_t colon = json.find(':', sp_pos);
    if (colon == std::string::npos) {
        return false;
    }
    char * endp = nullptr;
    const float val = strtof(json.c_str() + colon + 1, &endp);
    if (endp == json.c_str() + colon + 1) {
        return false;
    }
    out_speed = val;
    return true;
}

void trigger_ctl_abort() {
    const int fd = open("/dev/llm/ctl", O_WRONLY);
    if (fd >= 0) {
        const char msg[] = "abort\n";
        (void)write(fd, msg, sizeof(msg) - 1);
        close(fd);
    }
}

struct WorkerConfig {
    std::string device_path = "/dev/llm/nemotron-json";
    int query_interval_ms = 500;
    int llm_timeout_ms = 28000;
};

void llm_io_worker_main(WorkerConfig cfg) {
    // Pin background LLM I/O worker to CPU 3 (0x08) BEFORE main RT thread pins Core 0 (0x01)
    // so it does not contend with neutrino-llm-resmgr's dispatch thread on CPU 1 (0x02).
    struct sched_param sp{};
    sp.sched_priority = 10;
    pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
    pin_thread_runmask(0x08ULL, "rt_control_worker");
    g_bridge.worker_logs.reserve(64);
    g_bridge.worker_ready.store(true, std::memory_order_release);

    uint64_t seq = 1;
    while (!g_bridge.stop.load(std::memory_order_acquire)) {
        const uint32_t sidx = g_bridge.sensor_idx.load(std::memory_order_acquire);
        const SensorFrame frame = g_bridge.sensor_slots[sidx];

        char prompt[128];
        snprintf(prompt, sizeof(prompt),
                 "Dist=%.1fm Spd=1.2m/s. JSON action:",
                 frame.obstacle_m);

        const int wfd = open(cfg.device_path.c_str(), O_WRONLY | O_NONBLOCK);
        if (wfd < 0) {
            usleep(100000);
            continue;
        }
        const ssize_t wr = write(wfd, prompt, strlen(prompt));
        close(wfd);
        if (wr < 0) {
            usleep(100000);
            continue;
        }
        g_bridge.queries_sent.fetch_add(1, std::memory_order_relaxed);

        const int rfd = open(cfg.device_path.c_str(), O_RDONLY | O_NONBLOCK);
        if (rfd < 0) {
            usleep(100000);
            continue;
        }

        std::string response;
        const uint64_t deadline_ns =
            monotonic_now_ns() + static_cast<uint64_t>(cfg.llm_timeout_ms) * 1000000ULL;
        bool timed_out = false;

        while (!g_bridge.stop.load(std::memory_order_acquire)) {
            const uint64_t now_ns = monotonic_now_ns();
            if (now_ns >= deadline_ns) {
                timed_out = true;
                break;
            }
            const uint64_t rem_us = std::min<uint64_t>((deadline_ns - now_ns) / 1000ULL, 200000ULL);
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(rfd, &rfds);
            struct timeval tv{};
            tv.tv_sec = static_cast<time_t>(rem_us / 1000000ULL);
            tv.tv_usec = static_cast<suseconds_t>(rem_us % 1000000ULL);

            const int sret = select(rfd + 1, &rfds, nullptr, nullptr, &tv);
            if (sret < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (sret == 0) {
                continue;
            }

            char buf[256];
            const ssize_t n = read(rfd, buf, sizeof(buf));
            if (n > 0) {
                response.append(buf, static_cast<size_t>(n));
            } else if (n == 0) {
                break; // Clean EOF
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            } else {
                break;
            }
        }
        close(rfd);

        if (timed_out) {
            trigger_ctl_abort();
            g_bridge.queries_aborted.fetch_add(1, std::memory_order_relaxed);
            char logbuf[160];
            snprintf(logbuf, sizeof(logbuf),
                     "[rt_control_worker] Query timed out (>%d ms); triggered /dev/llm/ctl abort\n",
                     cfg.llm_timeout_ms);
            g_bridge.worker_logs.emplace_back(logbuf);
        } else if (!response.empty()) {
            Action act = Action::STOP;
            float spd = 0.0f;
            if (parse_control_json(response, act, spd)) {
                const uint32_t next_idx =
                    1U - g_bridge.setpoint_idx.load(std::memory_order_relaxed);
                g_bridge.setpoint_slots[next_idx] =
                    ControlSetpoint{seq++, ClockCycles(), act, spd, true};
                g_bridge.setpoint_idx.store(next_idx, std::memory_order_release);
                g_bridge.queries_ok.fetch_add(1, std::memory_order_relaxed);
                char logbuf[384];
                snprintf(logbuf, sizeof(logbuf),
                         "[rt_control_worker] Parsed JSON -> action=%s speed=%.2f raw=%s",
                         action_name(act), spd, response.c_str());
                g_bridge.worker_logs.emplace_back(logbuf);
            }
        }

        // Sleep in small slices so shutdown is responsive.
        const int sleep_steps = std::max(1, cfg.query_interval_ms / 100);
        for (int i = 0; i < sleep_steps && !g_bridge.stop.load(std::memory_order_acquire); ++i) {
            usleep(100000);
        }
    }
}

double percentile_sorted(const std::vector<double> & sorted, double p) {
    if (sorted.empty()) {
        return 0.0;
    }
    const double idx = (p / 100.0) * static_cast<double>(sorted.size() - 1);
    const size_t lo = static_cast<size_t>(idx);
    const size_t hi = std::min(lo + 1, sorted.size() - 1);
    const double frac = idx - static_cast<double>(lo);
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

void print_usage(const char * prog) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  --duration <sec>        Benchmark duration in seconds (default: 30)\n"
            "  --device <path>         LLM JSON device path (default: /dev/llm/nemotron-json)\n"
            "  --query-ms <ms>         Interval between LLM queries (default: 500)\n"
            "  --llm-timeout-ms <ms>   LLM deadline before /dev/llm/ctl abort (default: 28000)\n"
            "  --stale-ms <ms>         Setpoint staleness safe-stop threshold (default: 30000)\n"
            "  --threshold-us <us>     Pass/fail jitter threshold (default: 50.0)\n"
            "  --csv <path>            Optional CSV output of Core 0 1 kHz jitter\n",
            prog);
}

} // namespace

int main(int argc, char ** argv) {
    int duration_sec = 30;
    int stale_ms = 30000;
    double pass_threshold_us = kDefaultPassThresholdUs;
    std::string csv_path;
    WorkerConfig wcfg{};

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--duration" && i + 1 < argc) {
            duration_sec = atoi(argv[++i]);
        } else if (arg == "--device" && i + 1 < argc) {
            wcfg.device_path = argv[++i];
        } else if (arg == "--query-ms" && i + 1 < argc) {
            wcfg.query_interval_ms = atoi(argv[++i]);
        } else if (arg == "--llm-timeout-ms" && i + 1 < argc) {
            wcfg.llm_timeout_ms = atoi(argv[++i]);
        } else if (arg == "--stale-ms" && i + 1 < argc) {
            stale_ms = atoi(argv[++i]);
        } else if (arg == "--threshold-us" && i + 1 < argc) {
            pass_threshold_us = atof(argv[++i]);
        } else if (arg == "--csv" && i + 1 < argc) {
            csv_path = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown option: %s\n", arg.c_str());
            print_usage(argv[0]);
            return 1;
        }
    }

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    // CRITICAL: Spawn & pin the background LLM I/O thread on Core 1 (0x02) BEFORE pinning
    // the RT main thread to Core 0 (0x01) with _NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT.
    std::thread io_worker(llm_io_worker_main, wcfg);
    while (!g_bridge.worker_ready.load(std::memory_order_acquire) &&
           !g_bridge.stop.load(std::memory_order_acquire)) {
        usleep(1000);
    }

    const size_t total_ticks = static_cast<size_t>(duration_sec) * 1000U;
    std::vector<double> jitter_us(total_ticks, 0.0);
    size_t recorded_samples = 0;

    // Lock already-allocated pages (MCL_CURRENT) so background worker I/O does not contend
    // on MCL_FUTURE kernel address-space locks during Core 0 RT execution.
    if (mlockall(MCL_CURRENT) != 0) {
        fprintf(stderr, "Warning: mlockall(MCL_CURRENT) failed: %s\n", strerror(errno));
    }

    pin_thread_runmask(0x01ULL, "rt_control_core0");

    struct sched_param sp{};
    sp.sched_priority = 50;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
        fprintf(stderr, "Warning: sched_setscheduler(SCHED_FIFO, 50) failed: %s\n", strerror(errno));
    }

    const uint64_t cycles_per_sec = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    const int chid = ChannelCreate(_NTO_CHF_FIXED_PRIORITY);
    const int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev{};
    SIGEV_PULSE_INIT(&ev, coid, 50, kPulseCodeTimer, 0);
    const timer_t timer_id = TimerCreate(CLOCK_MONOTONIC, &ev);
    if (chid == -1 || coid == -1 || timer_id == -1) {
        fprintf(stderr, "Error: failed to initialize QNX RT timer\n");
        g_bridge.stop.store(true, std::memory_order_release);
        io_worker.join();
        return 1;
    }

    struct _itimer itime{};
    itime.nsec = monotonic_now_ns() + 2000000ULL;
    itime.interval_nsec = kPeriodNs;
    if (TimerSettime(timer_id, TIMER_ABSTIME | TIMER_PRECISE, &itime, nullptr) == -1) {
        fprintf(stderr, "TimerSettime failed: %s\n", strerror(errno));
        g_bridge.stop.store(true, std::memory_order_release);
        io_worker.join();
        return 1;
    }

    // 10 ms warmup
    size_t warmup_seen = 0;
    uint64_t anchor_cycles = 0;
    while (warmup_seen < kWarmupTicks && !g_bridge.stop.load(std::memory_order_acquire)) {
        struct _pulse pulse{};
        if (MsgReceivePulse(chid, &pulse, sizeof(pulse), nullptr) == 0 &&
            pulse.code == kPulseCodeTimer) {
            ++warmup_seen;
            if (warmup_seen == kWarmupTicks) {
                anchor_cycles = ClockCycles();
            }
        }
    }

    const uint64_t stale_cycles =
        (static_cast<uint64_t>(stale_ms) * cycles_per_sec) / 1000ULL;
    size_t over_thresh = 0;

    // Hard Real-Time 1 kHz Control Loop on Core 0: zero heap allocations, zero blocking syscalls.
    for (size_t tick = 1; tick <= total_ticks && !g_bridge.stop.load(std::memory_order_acquire); ++tick) {
        struct _pulse pulse{};
        if (MsgReceivePulse(chid, &pulse, sizeof(pulse), nullptr) != 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pulse.code != kPulseCodeTimer) {
            continue;
        }

        const uint64_t now_cycles = ClockCycles();
        const uint64_t expected_cycles = anchor_cycles + static_cast<uint64_t>(
            (static_cast<unsigned __int128>(tick) * kPeriodNs * cycles_per_sec) / 1000000000ULL);
        const int64_t diff_cycles =
            static_cast<int64_t>(now_cycles) - static_cast<int64_t>(expected_cycles);
        const double err_us = (std::fabs(static_cast<double>(diff_cycles)) * 1e6) /
                              static_cast<double>(cycles_per_sec);
        jitter_us[recorded_samples++] = err_us;
        if (err_us > pass_threshold_us) {
            ++over_thresh;
        }

        // Publish synthetic LiDAR frame lock-free to worker.
        const uint32_t next_sidx = 1U - g_bridge.sensor_idx.load(std::memory_order_relaxed);
        const float dist = ((tick / 5000U) % 2U == 0U) ? 0.4f : 4.5f;
        g_bridge.sensor_slots[next_sidx] = SensorFrame{tick, dist, static_cast<uint32_t>((tick / 5000U) % 4U + 1U)};
        g_bridge.sensor_idx.store(next_sidx, std::memory_order_release);

        // Read latest LLM setpoint lock-free; check staleness purely via ClockCycles() (no syscall).
        const uint32_t pidx = g_bridge.setpoint_idx.load(std::memory_order_acquire);
        const ControlSetpoint sp_cur = g_bridge.setpoint_slots[pidx];
        if (!sp_cur.valid || (now_cycles - sp_cur.updated_cycles) > stale_cycles) {
            g_bridge.safe_stop_ticks.fetch_add(1, std::memory_order_relaxed);
        }
    }

    jitter_us.resize(recorded_samples);

    g_bridge.stop.store(true, std::memory_order_release);
    TimerDestroy(timer_id);
    ConnectDetach(coid);
    ChannelDestroy(chid);
    io_worker.join();

    if (jitter_us.empty()) {
        fprintf(stderr, "No samples recorded.\n");
        return 1;
    }

    if (!csv_path.empty()) {
        FILE * fp = fopen(csv_path.c_str(), "w");
        if (fp != nullptr) {
            fprintf(fp, "tick,jitter_us\n");
            for (size_t i = 0; i < jitter_us.size(); ++i) {
                fprintf(fp, "%zu,%.3f\n", i, jitter_us[i]);
            }
            fclose(fp);
        }
    }

    std::vector<double> sorted = jitter_us;
    std::sort(sorted.begin(), sorted.end());

    printf("=== rt_control_client (Core 0 1 kHz SCHED_FIFO + Core 3 /dev/llm/nemotron-json) ===\n");
    for (const auto & line : g_bridge.worker_logs) {
        fputs(line.c_str(), stdout);
    }
    printf("Samples: %zu | >%.1f us: %zu | min: %.2f us | p50: %.2f us | p99: %.2f us | p99.9: %.2f us | max: %.2f us\n",
           sorted.size(), pass_threshold_us, over_thresh,
           sorted.front(), percentile_sorted(sorted, 50.0),
           percentile_sorted(sorted, 99.0), percentile_sorted(sorted, 99.9), sorted.back());
    printf("LLM queries: sent=%" PRIu64 " ok=%" PRIu64 " aborted=%" PRIu64 " | safe_stop_ticks=%" PRIu64 "\n",
           g_bridge.queries_sent.load(), g_bridge.queries_ok.load(),
           g_bridge.queries_aborted.load(), g_bridge.safe_stop_ticks.load());
    printf("Status: %s (target max < %.1f us)\n",
           sorted.back() < pass_threshold_us ? "PASS" : "FAIL", pass_threshold_us);

    return sorted.back() < pass_threshold_us ? 0 : 2;
}
