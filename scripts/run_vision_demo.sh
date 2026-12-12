#!/bin/sh
# On-target QNX 8.0 Closed-Loop Visual Autonomy & Real-Time Telemetry HUD Demo
# Usage:
#   ./run_vision_demo.sh [/data/neutrino-llm/models/gemma-2-2b-it-Q4_K_M.gguf] [rt_runmask]
# Example (default Core 0 RT loop):
#   ./run_vision_demo.sh /data/neutrino-llm/models/gemma-2-2b-it-Q4_K_M.gguf 0x01
# Example (Core 3 RT loop if BCM2711 USB/HDMI IRQs spike Core 0):
#   ./run_vision_demo.sh /data/neutrino-llm/models/gemma-2-2b-it-Q4_K_M.gguf 0x08

set -eu

MODEL_PATH="/data/neutrino-llm/models/gemma-2-2b-it-Q4_K_M.gguf"
RT_RUNMASK="0x08"
LLM_RUNMASK="0x04"
STRESS_FLAG=""
SHM_DIR="/dev/shmem"

POS_IDX=0
for arg in "$@"; do
    case "${arg}" in
        --stress)
            STRESS_FLAG="--stress"
            ;;
        *)
            POS_IDX=$((POS_IDX + 1))
            if [ "${POS_IDX}" -eq 1 ]; then
                MODEL_PATH="${arg}"
            elif [ "${POS_IDX}" -eq 2 ]; then
                RT_RUNMASK="${arg}"
            elif [ "${POS_IDX}" -eq 3 ]; then
                LLM_RUNMASK="${arg}"
            fi
            ;;
    esac
done

RESMGR_PID=""
SERVER_PID=""
WATCHDOG_PID=""

cleanup() {
    echo ""
    echo "[run_vision_demo] Stopping background services..."
    [ -n "${WATCHDOG_PID}" ] && kill -INT "${WATCHDOG_PID}" 2>/dev/null || true
    [ -n "${SERVER_PID}" ] && kill -INT "${SERVER_PID}" 2>/dev/null || true
    [ -n "${RESMGR_PID}" ] && kill -INT "${RESMGR_PID}" 2>/dev/null || true
    wait 2>/dev/null || true
    echo "[run_vision_demo] Clean exit."
}
trap cleanup EXIT INT TERM

echo "============================================================"
echo " Neutrino-LLM v3: Visual Autonomy & RT Telemetry HUD (QNX 8.0)"
echo " Model: ${MODEL_PATH} | RT Runmask: ${RT_RUNMASK}"
echo "============================================================"

# 1. Start Native QNX Resource Manager (Core 2 by default, runmask=0x04)
echo "[1/4] Starting neutrino-llm-resmgr (/dev/llm/gemma-json, runmask=${LLM_RUNMASK})..."
./neutrino-llm-resmgr --gemma "${MODEL_PATH}" --ctx 2048 --threads 2 --max-tokens 24 --runmask "${LLM_RUNMASK}" \
    > "${SHM_DIR}/demo_resmgr.log" 2>&1 &
RESMGR_PID=$!

i=0
while [ ! -e /dev/llm/ctl ] && [ "${i}" -lt 15 ]; do
    sleep 1
    i=$((i + 1))
done
if [ ! -e /dev/llm/ctl ]; then
    echo "ERROR: /dev/llm/ctl did not appear within 15s."
    tail -n 20 "${SHM_DIR}/demo_resmgr.log" 2>/dev/null || true
    exit 1
fi
sleep 1

echo "preload gemma" > /dev/llm/ctl
echo "Waiting for Gemma 2 2B preload (up to 60s)..."
i=0
READY=0
while [ "${i}" -lt 60 ]; do
    if grep -q '"active_model":"gemma"' /dev/llm/status 2>/dev/null; then
        READY=1
        break
    fi
    sleep 1
    i=$((i + 1))
done
if [ "${READY}" -ne 1 ]; then
    echo "ERROR: Gemma preload timed out."
    exit 1
fi

# 2. Start HTTP/REST llama-server baseline (127.0.0.1:8080 over io-sock)
echo "[2/4] Starting llama-server (HTTP 127.0.0.1:8080, -t 2)..."
./llama-server -m "${MODEL_PATH}" --host 127.0.0.1 --port 8080 -t 2 -c 2048 -n 24 --parallel 1 \
    > "${SHM_DIR}/demo_llama_server.log" 2>&1 &
SERVER_PID=$!

echo "Waiting for llama-server GET /health == 200 OK (up to 90s)..."
i=0
HTTP_READY=0
while [ "${i}" -lt 90 ]; do
    if ./qnx-http-client --health --host 127.0.0.1 --port 8080 >/dev/null 2>&1; then
        HTTP_READY=1
        break
    fi
    sleep 1
    i=$((i + 1))
done
if [ "${HTTP_READY}" -ne 1 ]; then
    echo "ERROR: llama-server did not return 200 OK within 90s."
    tail -n 20 "${SHM_DIR}/demo_llama_server.log" 2>/dev/null || true
    exit 1
fi

# 3. Start Continuous 1 kHz Real-Time Watchdog publishing lock-free SHM telemetry
echo "[3/4] Starting rt_watchdog (--duration 0 --shm --rt-runmask ${RT_RUNMASK})..."
./rt_watchdog --duration 0 --prio 50 --rt-runmask "${RT_RUNMASK}" --shm \
    > "${SHM_DIR}/demo_watchdog.log" 2>&1 &
WATCHDOG_PID=$!
sleep 1

# 4. Launch Native QNX Screen Vision & Telemetry HUD (Core 1, runmask=0x02)
echo "[4/4] Launching neutrino-vision-hud ([T] IPC/HTTP, [S] Stress, [B] Report, [Q] Quit)..."
export LD_LIBRARY_PATH="/data/neutrino-llm/lib:/usr/lib:/lib:${LD_LIBRARY_PATH:-}"
./neutrino-vision-hud --ipc-device /dev/llm/gemma-json --http-host 127.0.0.1 --http-port 8080 --camera-unit 4 ${STRESS_FLAG}
