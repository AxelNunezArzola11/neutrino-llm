#!/usr/bin/env bash
# Comparative Linux benchmark harness for Raspberry Pi 4B (64-bit Raspberry Pi OS / Ubuntu).
# Runs linux_rt_watchdog under:
#   (a) Stock Linux + Ollama HTTP REST (nemotron-mini / gemma2:2b)
#   (b) Stock Linux + llama.cpp (llama-cli) pinned to Cores 1-3 vs unpinned
# Usage:
#   sudo ./run_linux_ollama_bench.sh [--gguf /path/to/model.gguf] [--llama-cli /path/to/llama-cli]

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT_DIR="${SCRIPT_DIR}/results"
DURATION="${DURATION:-30}"
OLLAMA_MODEL="${OLLAMA_MODEL:-nemotron-mini}"
GGUF_PATH=""
LLAMA_CLI="${LLAMA_CLI:-$(command -v llama-cli 2>/dev/null || true)}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --gguf) GGUF_PATH="$2"; shift 2 ;;
        --llama-cli) LLAMA_CLI="$2"; shift 2 ;;
        --ollama-model) OLLAMA_MODEL="$2"; shift 2 ;;
        --duration) DURATION="$2"; shift 2 ;;
        *) echo "Unknown arg: $1" >&2; exit 1 ;;
    esac
done

mkdir -p "${OUT_DIR}"

echo "[linux_bench] Compiling linux_rt_watchdog..."
g++ -O3 -std=c++17 -Wall -Wextra -Werror -pthread \
    "${SCRIPT_DIR}/linux_rt_watchdog.cpp" -o "${SCRIPT_DIR}/linux_rt_watchdog"

echo "[linux_bench] Host info:"
uname -a
free -m
if command -v vcgencmd >/dev/null 2>&1; then
    vcgencmd measure_temp || true
fi

# 1. Idle Linux baseline (Core 0 pinned)
echo "[linux_bench] Running Baseline 1: Linux Idle (Core 0 pinned)..."
"${SCRIPT_DIR}/linux_rt_watchdog" --duration "${DURATION}" --prio 50 --cpu 0 \
    --csv "${OUT_DIR}/linux_jitter_idle.csv" || true

# 2. Linux + Ollama HTTP REST load
if command -v curl >/dev/null 2>&1 && curl -sf http://localhost:11434/api/tags >/dev/null 2>&1; then
    echo "[linux_bench] Running Baseline 2: Linux + Ollama HTTP (${OLLAMA_MODEL})..."
    (
        for i in 1 2 3 4 5; do
            T0=$(date +%s%3N)
            curl -s http://localhost:11434/api/generate \
                -d "{\"model\":\"${OLLAMA_MODEL}\",\"prompt\":\"Dist=0.4m Spd=1.2m/s. Decide action in JSON.\",\"stream\":false,\"options\":{\"num_thread\":3,\"num_ctx\":2048,\"num_predict\":64}}" \
                >/dev/null || true
            T1=$(date +%s%3N)
            echo "[ollama_load] req=${i} latency_ms=$((T1 - T0))"
        done
    ) &
    LOAD_PID=$!
    sleep 1
    "${SCRIPT_DIR}/linux_rt_watchdog" --duration "${DURATION}" --prio 50 --cpu 0 \
        --csv "${OUT_DIR}/linux_jitter_ollama.csv" || true
    kill "${LOAD_PID}" 2>/dev/null || true
    wait "${LOAD_PID}" 2>/dev/null || true
    free -m > "${OUT_DIR}/linux_ram_ollama.txt"
else
    echo "[linux_bench] Ollama daemon not reachable on localhost:11434; skipping Ollama run."
fi

# 3. Linux + llama.cpp (apples-to-apples C++ baseline, pinned to Cores 1-3)
if [[ -n "${GGUF_PATH}" && -f "${GGUF_PATH}" && -n "${LLAMA_CLI}" && -x "${LLAMA_CLI}" ]]; then
    echo "[linux_bench] Running Baseline 3: Linux + llama-cli pinned to Cores 1-3 (--no-mmap, -t 3, -c 2048)..."
    taskset -c 1-3 "${LLAMA_CLI}" -m "${GGUF_PATH}" --no-mmap -t 3 -c 2048 -n 256 \
        -p "Explain real-time operating system scheduling and priority inheritance in detail." \
        >/dev/null 2>&1 &
    LOAD_PID=$!
    sleep 2
    "${SCRIPT_DIR}/linux_rt_watchdog" --duration "${DURATION}" --prio 50 --cpu 0 \
        --csv "${OUT_DIR}/linux_jitter_llamacpp_pinned.csv" || true
    kill "${LOAD_PID}" 2>/dev/null || true
    wait "${LOAD_PID}" 2>/dev/null || true
    free -m > "${OUT_DIR}/linux_ram_llamacpp.txt"
else
    echo "[linux_bench] --gguf or llama-cli not provided; skipping llama.cpp Linux baseline."
fi

if command -v vcgencmd >/dev/null 2>&1; then
    vcgencmd measure_temp || true
fi

echo "[linux_bench] Done. CSVs saved under ${OUT_DIR}/"
echo "[linux_bench] Generate Markdown table with:"
echo "  python3 ${SCRIPT_DIR}/generate_comparison.py --qnx ../../docs/benchmarks/qnx_jitter_pinned.csv --linux-ollama ${OUT_DIR}/linux_jitter_ollama.csv --linux-llamacpp ${OUT_DIR}/linux_jitter_llamacpp_pinned.csv"
