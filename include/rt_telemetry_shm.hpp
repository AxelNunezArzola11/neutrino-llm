// ARMv8-safe lock-free shared-memory telemetry between RT Core (rt_watchdog)
// and Core 1 HUD (neutrino-vision-hud) via /dev/shmem/neutrino_rt_telemetry.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace neutrino_llm {

constexpr const char * kRtTelemetryShmName = "/neutrino_rt_telemetry";
constexpr uint32_t kRtTelemetryMagic = 0x4E525431U; // "NRT1"
constexpr uint32_t kRtTelemetryVersion = 1U;
constexpr size_t kRtRingCapacity = 256U; // Last 256 ms of 1 kHz jitter samples

inline uint64_t double_to_u64(double v) {
    uint64_t out = 0;
    std::memcpy(&out, &v, sizeof(out));
    return out;
}

inline double u64_to_double(uint64_t bits) {
    double out = 0.0;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

inline uint32_t float_to_u32(float v) {
    uint32_t out = 0;
    std::memcpy(&out, &v, sizeof(out));
    return out;
}

inline float u32_to_float(uint32_t bits) {
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

// Cache line 0: 100 ms SeqLock summary (O(1) writer on RT Core).
struct alignas(64) RtTelemetrySummary {
    uint32_t magic;
    uint32_t version;
    std::atomic<uint64_t> seq; // Even = stable, Odd = writer in progress

    std::atomic<uint64_t> total_samples;
    std::atomic<uint64_t> violations_gt_50us;
    std::atomic<uint64_t> min_us_bits;
    std::atomic<uint64_t> max_us_bits;
    std::atomic<uint64_t> last_us_bits;
};

// Separate cache line: 1 kHz ring buffer for live HUD oscilloscope & Core 1 p50/p99.
struct alignas(64) RtTelemetryRing {
    std::atomic<uint32_t> ring_head; // Monotonic write index
    std::atomic<uint32_t> ring_us_bits[kRtRingCapacity];
};

struct RtTelemetryShm {
    RtTelemetrySummary summary;
    RtTelemetryRing    ring;
};

struct RtTelemetrySnapshot {
    uint64_t total_samples = 0;
    uint64_t violations_gt_50us = 0;
    double   min_us = 0.0;
    double   max_us = 0.0;
    double   last_us = 0.0;
    uint32_t ring_head = 0;
    float    ring_us[kRtRingCapacity]{};
};

// RT Core (1 kHz hot path): O(1) lock-free ring write.
inline void rt_telemetry_push_sample(RtTelemetryShm * shm, float jitter_us) {
    const uint32_t head = shm->ring.ring_head.load(std::memory_order_relaxed);
    shm->ring.ring_us_bits[head & (kRtRingCapacity - 1U)].store(
        float_to_u32(jitter_us), std::memory_order_relaxed);
    shm->ring.ring_head.store(head + 1U, std::memory_order_release);
}

// RT Core (every 100 ms): O(1) ARMv8-safe SeqLock summary publish.
inline void rt_telemetry_publish_summary(RtTelemetryShm * shm,
                                         uint64_t total_samples,
                                         uint64_t violations_gt_50us,
                                         double min_us,
                                         double max_us,
                                         double last_us) {
    const uint64_t s = shm->summary.seq.load(std::memory_order_relaxed);
    shm->summary.seq.store(s + 1U, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);

    shm->summary.total_samples.store(total_samples, std::memory_order_relaxed);
    shm->summary.violations_gt_50us.store(violations_gt_50us, std::memory_order_relaxed);
    shm->summary.min_us_bits.store(double_to_u64(min_us), std::memory_order_relaxed);
    shm->summary.max_us_bits.store(double_to_u64(max_us), std::memory_order_relaxed);
    shm->summary.last_us_bits.store(double_to_u64(last_us), std::memory_order_relaxed);

    std::atomic_thread_fence(std::memory_order_release);
    shm->summary.seq.store(s + 2U, std::memory_order_release);
}

// Core 1 HUD (30 Hz): lock-free snapshot read with ARMv8 acquire fences.
inline bool rt_telemetry_read_snapshot(const RtTelemetryShm * shm, RtTelemetrySnapshot & out) {
    if (shm == nullptr ||
        shm->summary.magic != kRtTelemetryMagic ||
        shm->summary.version != kRtTelemetryVersion) {
        return false;
    }

    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint64_t s1 = shm->summary.seq.load(std::memory_order_acquire);
        if ((s1 & 1U) != 0U) {
            continue;
        }
        const uint64_t total = shm->summary.total_samples.load(std::memory_order_relaxed);
        const uint64_t viol = shm->summary.violations_gt_50us.load(std::memory_order_relaxed);
        const uint64_t min_b = shm->summary.min_us_bits.load(std::memory_order_relaxed);
        const uint64_t max_b = shm->summary.max_us_bits.load(std::memory_order_relaxed);
        const uint64_t last_b = shm->summary.last_us_bits.load(std::memory_order_relaxed);

        std::atomic_thread_fence(std::memory_order_acquire);
        const uint64_t s2 = shm->summary.seq.load(std::memory_order_relaxed);
        if (s1 == s2) {
            out.total_samples = total;
            out.violations_gt_50us = viol;
            out.min_us = u64_to_double(min_b);
            out.max_us = u64_to_double(max_b);
            out.last_us = u64_to_double(last_b);

            // Ring buffer read independently via ring_head acquire.
            out.ring_head = shm->ring.ring_head.load(std::memory_order_acquire);
            for (size_t i = 0; i < kRtRingCapacity; ++i) {
                out.ring_us[i] = u32_to_float(
                    shm->ring.ring_us_bits[i].load(std::memory_order_relaxed));
            }
            return true;
        }
    }
    return false;
}

} // namespace neutrino_llm
