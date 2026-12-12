#!/bin/sh
# Capture a bounded RAM-only QNX 8.0 kernel trace (.kev) proving zero Core 0
# preemption while neutrino-llm-resmgr saturates Cores 1-3 and rt_watchdog runs on Core 0.
# Run directly on the Raspberry Pi 4B QNX 8.0 target.

set -eu

DURATION="${1:-5}"
OUT_DIR="${2:-/data/neutrino-llm}"
OUT_KEV="${OUT_DIR}/neutrino_trace.kev"
SHMEM_KEV="/dev/shmem/neutrino.kev"

echo "[capture_qnx_trace] Checking tracelogger and instrumented kernel (procnto-smp-instr)..."

TRACELOGGER_BIN="$(command -v tracelogger 2>/dev/null || echo /usr/sbin/tracelogger)"
if [ ! -x "${TRACELOGGER_BIN}" ]; then
    echo "[capture_qnx_trace] ERROR: tracelogger not found at ${TRACELOGGER_BIN}." >&2
    echo "[capture_qnx_trace] Ensure QNX instrumented tracing tools are installed on target." >&2
    exit 1
fi

# Probe whether the running kernel supports instrumented tracing (procnto-smp-instr vs procnto-smp).
if ! "${TRACELOGGER_BIN}" -n 1 -s 1 -f /dev/shmem/probe_trace.kev >/dev/null 2>&1; then
    rm -f /dev/shmem/probe_trace.kev
    echo "[capture_qnx_trace] NOTE: Instrumented kernel tracing returned ENOSYS / unavailable." >&2
    echo "[capture_qnx_trace] This target is likely running standard 'procnto-smp' instead of 'procnto-smp-instr'." >&2
    echo "[capture_qnx_trace] Boot with 'procnto-smp-instr' to capture .kev kernel traces for QNX System Profiler." >&2
    exit 2
fi
rm -f /dev/shmem/probe_trace.kev

mkdir -p "${OUT_DIR}"
rm -f "${SHMEM_KEV}"

echo "[capture_qnx_trace] Starting RAM-only ring trace (${SHMEM_KEV}, <=32 MB, Core 1 prio 20) for ${DURATION}s..."
# -w: wide mode off/ring; -n 4 -s 32: bounded RAM ring; -F: filter classes; pinned off Core 0 via on -C 1 -p 20.
on -C 1 -p 20 "${TRACELOGGER_BIN}" -r -n 4 -s 32 -F -c -f "${SHMEM_KEV}" &
TL_PID=$!

# Run rt_watchdog on Core 0 with TraceEvent() user markers enabled.
./rt_watchdog --duration "${DURATION}" --prio 50 --runmask 0x01 --trace --csv "${OUT_DIR}/trace_run_jitter.csv" || true

# Stop tracelogger cleanly and flush RAM buffer to SD only AFTER RT measurement completes.
kill -INT "${TL_PID}" 2>/dev/null || true
wait "${TL_PID}" 2>/dev/null || true

if [ -f "${SHMEM_KEV}" ]; then
    cp "${SHMEM_KEV}" "${OUT_KEV}"
    rm -f "${SHMEM_KEV}"
    echo "[capture_qnx_trace] Saved kernel trace to ${OUT_KEV} ($(ls -lh "${OUT_KEV}" | awk '{print $5}'))"
    if command -v traceprinter >/dev/null 2>&1; then
        echo "[capture_qnx_trace] First 30 traceprinter lines:"
        traceprinter -f "${OUT_KEV}" | head -n 30 || true
    fi
else
    echo "[capture_qnx_trace] WARNING: ${SHMEM_KEV} was not produced." >&2
    exit 1
fi
