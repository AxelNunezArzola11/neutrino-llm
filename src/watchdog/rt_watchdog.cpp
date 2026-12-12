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
#include <sys/siginfo.h>
#include <sys/syspage.h>
#include <sys/trace.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

#include "../../include/rt_telemetry_shm.hpp"

namespace {

constexpr int kPulseCodeTimer = _PULSE_CODE_MINAVAIL + 1;
constexpr uint64_t kPeriodNs = 1000000ULL; // 1 kHz = 1 ms = 1,000,000 ns
constexpr uint32_t kTargetClockPeriodNs = 10000U; // 10 us resolution
constexpr size_t kWarmupTicks = 10U; // 10 ms warmup before measurement window
constexpr double kPassThresholdUs = 50.0;

std::atomic<bool> g_stop{false};

void signal_handler(int) {
    g_stop.store(true);
}

void print_usage(const char * prog) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  --duration   <sec>  Benchmark duration in seconds (default: 30; 0 = continuous)\n"
            "  --prio       <n>    SCHED_FIFO priority (default: 50)\n"
            "  --runmask    <hex>  CPU runmask (e.g. 0x01 = Core 0 isolated, 0x08 = Core 3)\n"
            "  --rt-runmask <hex>  Alias for --runmask\n"
            "  --csv        <path> Optional CSV output file of per-tick jitter_us\n"
            "  --shm        [name] Publish lock-free telemetry to /dev/shmem (default: %s)\n"
            "  --trace             Emit QNX TraceEvent() user markers for tracelogger\n",
            prog, neutrino_llm::kRtTelemetryShmName);
}

bool pin_thread_runmask(uint64_t mask_bits) {
    if (mask_bits == 0) {
        return true;
    }
    const int num_cpus = _syspage_ptr->num_cpu;
    if (num_cpus <= 0) {
        fprintf(stderr, "Error: invalid _syspage_ptr->num_cpu=%d\n", num_cpus);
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

    bool any_cpu = false;
    const int max_bits = std::min(num_cpus, 64);
    for (int cpu = 0; cpu < max_bits; ++cpu) {
        if ((mask_bits & (1ULL << cpu)) != 0ULL) {
            RMSK_SET(cpu, runp);
            RMSK_SET(cpu, inheritp);
            any_cpu = true;
        }
    }

    if (!any_cpu) {
        fprintf(stderr, "Error: runmask 0x%" PRIx64 " selects 0 valid CPUs (num_cpu=%d)\n",
                mask_bits, num_cpus);
        return false;
    }

    if (ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT, rmask) == -1) {
        fprintf(stderr,
                "Error: ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT, mask=0x%" PRIx64
                ") failed: %s\n",
                mask_bits, strerror(errno));
        return false;
    }

    printf("Pinned rt_watchdog to CPU runmask 0x%" PRIx64 " (num_cpu=%d)\n",
           mask_bits, num_cpus);
    return true;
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

} // namespace

int main(int argc, char ** argv) {
    int duration_sec = 30;
    int sched_prio = 50;
    uint64_t runmask = 0x01ULL;
    std::string csv_path;
    std::string shm_name;
    bool enable_shm = false;
    bool enable_trace = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--duration" && i + 1 < argc) {
            duration_sec = atoi(argv[++i]);
        } else if (arg == "--prio" && i + 1 < argc) {
            sched_prio = atoi(argv[++i]);
        } else if ((arg == "--runmask" || arg == "--rt-runmask") && i + 1 < argc) {
            runmask = strtoull(argv[++i], nullptr, 0);
        } else if (arg == "--csv" && i + 1 < argc) {
            csv_path = argv[++i];
        } else if (arg == "--shm") {
            enable_shm = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                shm_name = argv[++i];
            } else {
                shm_name = neutrino_llm::kRtTelemetryShmName;
            }
        } else if (arg == "--trace") {
            enable_trace = true;
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown option: %s\n", arg.c_str());
            print_usage(argv[0]);
            return 1;
        }
    }

    if (duration_sec < 0) {
        fprintf(stderr, "Invalid --duration %d (must be >= 0)\n", duration_sec);
        return 1;
    }

    int shm_fd = -1;
    neutrino_llm::RtTelemetryShm * shm_ptr = nullptr;
    if (enable_shm) {
        shm_fd = shm_open(shm_name.c_str(), O_CREAT | O_RDWR, 0666);
        if (shm_fd < 0) {
            fprintf(stderr, "Error: shm_open(%s) failed: %s\n", shm_name.c_str(), strerror(errno));
            return 1;
        }
        if (ftruncate(shm_fd, static_cast<off_t>(sizeof(neutrino_llm::RtTelemetryShm))) != 0) {
            fprintf(stderr, "Error: ftruncate(%s) failed: %s\n", shm_name.c_str(), strerror(errno));
            close(shm_fd);
            shm_unlink(shm_name.c_str());
            return 1;
        }
        void * mapped = mmap(nullptr, sizeof(neutrino_llm::RtTelemetryShm),
                             PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
        if (mapped == MAP_FAILED) {
            fprintf(stderr, "Error: mmap(%s) failed: %s\n", shm_name.c_str(), strerror(errno));
            close(shm_fd);
            shm_unlink(shm_name.c_str());
            return 1;
        }
        std::memset(mapped, 0, sizeof(neutrino_llm::RtTelemetryShm));
        shm_ptr = static_cast<neutrino_llm::RtTelemetryShm *>(mapped);
        shm_ptr->summary.magic = neutrino_llm::kRtTelemetryMagic;
        shm_ptr->summary.version = neutrino_llm::kRtTelemetryVersion;
        shm_ptr->summary.seq.store(0, std::memory_order_release);
        shm_ptr->ring.ring_head.store(0, std::memory_order_release);
        printf("Publishing lock-free RT telemetry to /dev/shmem%s\n", shm_name.c_str());
    }

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        fprintf(stderr, "Warning: mlockall failed: %s\n", strerror(errno));
    }

    pin_thread_runmask(runmask);

    struct sched_param sp{};
    sp.sched_priority = sched_prio;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
        fprintf(stderr, "Warning: sched_setscheduler(SCHED_FIFO, prio=%d) failed: %s\n",
                sched_prio, strerror(errno));
    }

    struct _clockperiod old_period{};
    bool restore_clock_period = false;
    if (ClockPeriod(CLOCK_REALTIME, nullptr, &old_period, 0) == 0) {
        printf("Current ClockPeriod: %u ns (fract=%d)\n", old_period.nsec, old_period.fract);
        if (old_period.nsec > kTargetClockPeriodNs) {
            struct _clockperiod new_period{kTargetClockPeriodNs, 0};
            if (ClockPeriod(CLOCK_REALTIME, &new_period, &old_period, 0) == 0) {
                restore_clock_period = true;
                printf("Configured ClockPeriod to %u ns (was %u ns)\n",
                       kTargetClockPeriodNs, old_period.nsec);
            } else if (errno != ENOTSUP) {
                fprintf(stderr, "Warning: ClockPeriod(%u ns) failed: %s\n",
                        kTargetClockPeriodNs, strerror(errno));
            }
        }
    } else {
        fprintf(stderr, "Warning: ClockPeriod query failed: %s\n", strerror(errno));
    }

    const uint64_t cycles_per_sec = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    if (cycles_per_sec == 0) {
        fprintf(stderr, "Error: SYSPAGE cycles_per_sec is 0\n");
        if (restore_clock_period) {
            ClockPeriod(CLOCK_REALTIME, &old_period, nullptr, 0);
        }
        return 1;
    }

    const int chid = ChannelCreate(_NTO_CHF_FIXED_PRIORITY);
    if (chid == -1) {
        fprintf(stderr, "ChannelCreate failed: %s\n", strerror(errno));
        if (restore_clock_period) {
            ClockPeriod(CLOCK_REALTIME, &old_period, nullptr, 0);
        }
        return 1;
    }
    const int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1) {
        fprintf(stderr, "ConnectAttach failed: %s\n", strerror(errno));
        ChannelDestroy(chid);
        if (restore_clock_period) {
            ClockPeriod(CLOCK_REALTIME, &old_period, nullptr, 0);
        }
        return 1;
    }

    struct sigevent ev{};
    SIGEV_PULSE_INIT(&ev, coid, sched_prio, kPulseCodeTimer, 0);
    const timer_t timer_id = TimerCreate(CLOCK_MONOTONIC, &ev);
    if (timer_id == -1) {
        fprintf(stderr, "TimerCreate(CLOCK_MONOTONIC) failed: %s\n", strerror(errno));
        ConnectDetach(coid);
        ChannelDestroy(chid);
        if (restore_clock_period) {
            ClockPeriod(CLOCK_REALTIME, &old_period, nullptr, 0);
        }
        return 1;
    }

    const bool continuous = (duration_sec == 0);
    const size_t total_ticks = continuous ? 0U : static_cast<size_t>(duration_sec) * 1000U;
    std::vector<double> jitter_us;
    if (!continuous) {
        jitter_us.reserve(total_ticks);
    }

    struct timespec start_ts{};
    clock_gettime(CLOCK_MONOTONIC, &start_ts);

    // Arm first wakeup 2 ms in the future; tick 0 anchors ClockCycles() to actual timer phase.
    const uint64_t next_ns = static_cast<uint64_t>(start_ts.tv_sec) * 1000000000ULL +
                             static_cast<uint64_t>(start_ts.tv_nsec) + 2000000ULL;

    struct _itimer itime{};
    itime.nsec = next_ns;
    itime.interval_nsec = kPeriodNs;

    if (TimerSettime(timer_id, TIMER_ABSTIME | TIMER_PRECISE, &itime, nullptr) == -1) {
        fprintf(stderr, "TimerSettime(TIMER_ABSTIME | TIMER_PRECISE) failed: %s\n", strerror(errno));
        TimerDestroy(timer_id);
        ConnectDetach(coid);
        ChannelDestroy(chid);
        if (restore_clock_period) {
            ClockPeriod(CLOCK_REALTIME, &old_period, nullptr, 0);
        }
        return 1;
    }

    if (enable_trace) {
        TraceEvent(_NTO_TRACE_INSERTUSRSTREVENT, 1, "rt_watchdog_start");
    }

    // Consume kWarmupTicks (10 ms) warmup pulses, then anchor expected_cycles to the 10th pulse.
    size_t warmup_seen = 0;
    uint64_t anchor_cycles = 0;
    while (warmup_seen < kWarmupTicks && !g_stop.load()) {
        struct _pulse pulse{};
        const int rcvid = MsgReceivePulse(chid, &pulse, sizeof(pulse), nullptr);
        if (rcvid != 0) {
            if (errno == EINTR) {
                continue;
            }
            fprintf(stderr, "MsgReceivePulse warmup error: %s\n", strerror(errno));
            break;
        }
        if (pulse.code == kPulseCodeTimer) {
            ++warmup_seen;
            if (warmup_seen == kWarmupTicks) {
                anchor_cycles = ClockCycles();
            }
        }
    }
    const bool anchored = (warmup_seen == kWarmupTicks);

    const uint64_t expected_period_cycles = static_cast<uint64_t>(
        (static_cast<unsigned __int128>(kPeriodNs) * cycles_per_sec) / 1000000000ULL);
    uint64_t prev_cycles = anchor_cycles;
    uint64_t running_samples = 0;
    uint64_t over_50us = 0;
    double running_min_us = std::numeric_limits<double>::infinity();
    double running_max_us = 0.0;

    for (uint64_t tick = 1; anchored && (continuous || tick <= total_ticks) && !g_stop.load(); ++tick) {
        struct _pulse pulse{};
        const int rcvid = MsgReceivePulse(chid, &pulse, sizeof(pulse), nullptr);
        if (rcvid != 0) {
            if (errno == EINTR) {
                continue;
            }
            fprintf(stderr, "MsgReceivePulse error: %s\n", strerror(errno));
            break;
        }
        if (pulse.code != kPulseCodeTimer) {
            continue;
        }

        const uint64_t now_cycles = ClockCycles();
        const uint64_t delta_cycles = now_cycles - prev_cycles;
        prev_cycles = now_cycles;
        const int64_t diff_cycles = static_cast<int64_t>(delta_cycles) - static_cast<int64_t>(expected_period_cycles);
        const double err_us = (std::fabs(static_cast<double>(diff_cycles)) * 1e6) /
                              static_cast<double>(cycles_per_sec);
        ++running_samples;
        if (err_us < running_min_us) {
            running_min_us = err_us;
        }
        if (err_us > running_max_us) {
            running_max_us = err_us;
        }
        if (!continuous) {
            jitter_us.push_back(err_us);
        }
        if (err_us > kPassThresholdUs) {
            ++over_50us;
            if (enable_trace) {
                TraceEvent(_NTO_TRACE_INSERTUSRSTREVENT, 2, "rt_watchdog_spike");
            }
        }
        if (shm_ptr != nullptr) {
            neutrino_llm::rt_telemetry_push_sample(shm_ptr, static_cast<float>(err_us));
            if ((running_samples % 100ULL) == 0ULL) {
                neutrino_llm::rt_telemetry_publish_summary(
                    shm_ptr, running_samples, over_50us, running_min_us, running_max_us, err_us);
            }
        }
    }

    if (enable_trace) {
        TraceEvent(_NTO_TRACE_INSERTUSRSTREVENT, 3, "rt_watchdog_stop");
    }

    TimerDestroy(timer_id);
    ConnectDetach(coid);
    ChannelDestroy(chid);
    if (restore_clock_period) {
        ClockPeriod(CLOCK_REALTIME, &old_period, nullptr, 0);
    }
    if (shm_ptr != nullptr) {
        munmap(shm_ptr, sizeof(neutrino_llm::RtTelemetryShm));
        close(shm_fd);
        shm_unlink(shm_name.c_str());
    }

    if (running_samples == 0) {
        fprintf(stderr, "No samples recorded.\n");
        return 1;
    }

    if (continuous) {
        printf("=== rt_watchdog continuous (QNX 8.0, 1 kHz, SCHED_FIFO prio=%d, runmask=0x%" PRIx64 ") ===\n",
               sched_prio, runmask);
        printf("Samples: %" PRIu64 " | >50 us: %" PRIu64 " | min: %.2f us | max: %.2f us\n",
               running_samples, over_50us, running_min_us, running_max_us);
        printf("Status: %s (target max < %.1f us)\n",
               running_max_us < kPassThresholdUs ? "PASS" : "FAIL", kPassThresholdUs);
        return running_max_us < kPassThresholdUs ? 0 : 2;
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
            fprintf(stderr, "Failed to open CSV output %s: %s\n", csv_path.c_str(), strerror(errno));
        }
    }

    std::vector<double> sorted = jitter_us;
    std::sort(sorted.begin(), sorted.end());

    const double min_us = sorted.front();
    const double p50_us = percentile_sorted(sorted, 50.0);
    const double p99_us = percentile_sorted(sorted, 99.0);
    const double p999_us = percentile_sorted(sorted, 99.9);
    const double max_us = sorted.back();

    printf("=== rt_watchdog (QNX 8.0, 1 kHz, SCHED_FIFO prio=%d, runmask=0x%" PRIx64 ") ===\n",
           sched_prio, runmask);
    printf("Samples: %zu | >50 us: %" PRIu64 " | min: %.2f us | p50: %.2f us | p99: %.2f us | p99.9: %.2f us | max: %.2f us\n",
           sorted.size(), over_50us, min_us, p50_us, p99_us, p999_us, max_us);
    printf("Status: %s (target max < %.1f us)\n",
           max_us < kPassThresholdUs ? "PASS" : "FAIL", kPassThresholdUs);

    return max_us < kPassThresholdUs ? 0 : 2;
}
