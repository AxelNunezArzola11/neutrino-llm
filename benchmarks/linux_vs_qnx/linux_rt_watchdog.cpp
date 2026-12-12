// Portable Linux SCHED_FIFO 1 kHz real-time jitter benchmark with algorithmic parity
// to QNX src/watchdog/rt_watchdog.cpp.
// Build: g++ -O3 -std=c++17 -Wall -Wextra -Werror -pthread linux_rt_watchdog.cpp -o linux_rt_watchdog

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <string>
#include <vector>

namespace {

constexpr uint64_t kPeriodNs = 1000000ULL; // 1 kHz = 1 ms
constexpr size_t kWarmupTicks = 10U;       // 10 ms warmup
constexpr double kDefaultPassThresholdUs = 50.0;

std::atomic<bool> g_stop{false};

void signal_handler(int) {
    g_stop.store(true, std::memory_order_release);
}

uint64_t timespec_to_ns(const struct timespec & ts) {
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
           static_cast<uint64_t>(ts.tv_nsec);
}

struct timespec ns_to_timespec(uint64_t ns) {
    struct timespec ts{};
    ts.tv_sec = static_cast<time_t>(ns / 1000000000ULL);
    ts.tv_nsec = static_cast<long>(ns % 1000000000ULL);
    return ts;
}

void prefault_stack() {
    volatile uint8_t dummy[64 * 1024];
    for (size_t i = 0; i < sizeof(dummy); i += 4096) {
        dummy[i] = 0;
    }
}

void log_linux_env() {
    struct utsname uts{};
    if (uname(&uts) == 0) {
        printf("Linux Kernel: %s %s (%s)\n", uts.release, uts.version, uts.machine);
    }
    if (FILE * fp = fopen("/proc/sys/kernel/sched_rt_runtime_us", "r")) {
        char buf[64]{};
        if (fgets(buf, sizeof(buf), fp) != nullptr) {
            printf("sched_rt_runtime_us: %s", buf);
        }
        fclose(fp);
    }
    if (FILE * fp = fopen("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", "r")) {
        char buf[64]{};
        if (fgets(buf, sizeof(buf), fp) != nullptr) {
            printf("cpu0 scaling_governor: %s", buf);
        }
        fclose(fp);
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
            "  --duration <sec>      Benchmark duration in seconds (default: 30)\n"
            "  --prio <n>            SCHED_FIFO priority (default: 50)\n"
            "  --cpu <id>            Pin to single CPU core via sched_setaffinity (default: -1 unpinned)\n"
            "  --threshold-us <us>   Pass/fail jitter threshold in us (default: 50.0)\n"
            "  --csv <path>          Optional CSV output (tick,jitter_us)\n",
            prog);
}

} // namespace

int main(int argc, char ** argv) {
    int duration_sec = 30;
    int sched_prio = 50;
    int pin_cpu = -1;
    double pass_threshold_us = kDefaultPassThresholdUs;
    std::string csv_path;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--duration" && i + 1 < argc) {
            duration_sec = atoi(argv[++i]);
        } else if (arg == "--prio" && i + 1 < argc) {
            sched_prio = atoi(argv[++i]);
        } else if (arg == "--cpu" && i + 1 < argc) {
            pin_cpu = atoi(argv[++i]);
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

    if (duration_sec <= 0) {
        fprintf(stderr, "Invalid --duration %d\n", duration_sec);
        return 1;
    }

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    log_linux_env();

    if (pin_cpu >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(pin_cpu, &set);
        if (sched_setaffinity(0, sizeof(set), &set) != 0) {
            fprintf(stderr, "Error: sched_setaffinity(cpu=%d) failed: %s\n",
                    pin_cpu, strerror(errno));
            return 1;
        }
        printf("Pinned linux_rt_watchdog to CPU %d\n", pin_cpu);
    }

    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        fprintf(stderr, "Error: mlockall failed (run with sudo / CAP_IPC_LOCK): %s\n",
                strerror(errno));
        return 1;
    }
    prefault_stack();

    struct sched_param sp{};
    sp.sched_priority = sched_prio;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
        fprintf(stderr, "Error: sched_setscheduler(SCHED_FIFO, prio=%d) failed (run with sudo / CAP_SYS_NICE): %s\n",
                sched_prio, strerror(errno));
        return 1;
    }

    const size_t total_ticks = static_cast<size_t>(duration_sec) * 1000U;
    std::vector<double> jitter_us;
    jitter_us.reserve(total_ticks);

    struct timespec now_ts{};
    clock_gettime(CLOCK_MONOTONIC, &now_ts);
    uint64_t next_ns = timespec_to_ns(now_ts) + 2000000ULL;

    // 10 ms warmup
    for (size_t w = 0; w < kWarmupTicks && !g_stop.load(std::memory_order_acquire); ++w) {
        struct timespec target = ns_to_timespec(next_ns);
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &target, nullptr) == EINTR) {
            if (g_stop.load(std::memory_order_acquire)) {
                break;
            }
        }
        next_ns += kPeriodNs;
    }

    size_t over_thresh = 0;
    size_t overruns = 0;
    for (size_t tick = 0; tick < total_ticks && !g_stop.load(std::memory_order_acquire); ++tick) {
        struct timespec target = ns_to_timespec(next_ns);
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &target, nullptr) == EINTR) {
            if (g_stop.load(std::memory_order_acquire)) {
                break;
            }
        }
        if (g_stop.load(std::memory_order_acquire)) {
            break;
        }

        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        const uint64_t actual_ns = timespec_to_ns(now_ts);
        const int64_t diff_ns = static_cast<int64_t>(actual_ns) - static_cast<int64_t>(next_ns);
        const double err_us = std::fabs(static_cast<double>(diff_ns)) / 1000.0;
        jitter_us.push_back(err_us);
        if (err_us > pass_threshold_us) {
            ++over_thresh;
        }
        if (actual_ns > next_ns + kPeriodNs) {
            ++overruns;
            next_ns = actual_ns + kPeriodNs;
        } else {
            next_ns += kPeriodNs;
        }
    }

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
            printf("Wrote %zu samples to %s\n", jitter_us.size(), csv_path.c_str());
        } else {
            fprintf(stderr, "Failed to open CSV %s: %s\n", csv_path.c_str(), strerror(errno));
        }
    }

    std::vector<double> sorted = jitter_us;
    std::sort(sorted.begin(), sorted.end());

    const double min_us = sorted.front();
    const double p50_us = percentile_sorted(sorted, 50.0);
    const double p99_us = percentile_sorted(sorted, 99.0);
    const double p999_us = percentile_sorted(sorted, 99.9);
    const double max_us = sorted.back();

    printf("=== linux_rt_watchdog (Linux, 1 kHz, SCHED_FIFO prio=%d, cpu=%d) ===\n",
           sched_prio, pin_cpu);
    printf("Samples: %zu | >%.1f us: %zu | overruns: %zu | min: %.2f us | p50: %.2f us | p99: %.2f us | p99.9: %.2f us | max: %.2f us\n",
           sorted.size(), pass_threshold_us, over_thresh, overruns,
           min_us, p50_us, p99_us, p999_us, max_us);
    printf("Status: %s (target max < %.1f us)\n",
           max_us < pass_threshold_us ? "PASS" : "FAIL", pass_threshold_us);

    return max_us < pass_threshold_us ? 0 : 2;
}
