#!/bin/sh
# On-target QNX 8.0 comparative benchmark:
#   Architecture A: Native QNX Resource Manager IPC (neutrino-llm-resmgr -> /dev/llm/nemotron-json)
#   Architecture B: HTTP/REST Server over QNX io-sock TCP loopback (llama-server -> 127.0.0.1:8080)
# Run directly on the Raspberry Pi 4B QNX 8.0 target.
# Usage:
#   ./run_qnx_http_vs_ipc.sh /data/models/nemotron-mini-4b-instruct-q4_k_m.gguf [duration_sec]

set -eu

MODEL_PATH="${1:-/data/models/nemotron-mini-4b-instruct-q4_k_m.gguf}"
DURATION="${2:-30}"
OUT_DIR="/data/neutrino-llm/bench_http_vs_ipc"
SHM_DIR="/dev/shmem"

mkdir -p "${OUT_DIR}"

echo "============================================================"
echo " QNX 8.0 Architectural Benchmark: /dev/llm IPC vs HTTP REST"
echo " Model: ${MODEL_PATH} | Duration: ${DURATION}s"
echo "============================================================"

# --- Architecture A: Native QNX /dev/llm Resource Manager ---
echo ""
echo "[1/2] Starting Architecture A: neutrino-llm-resmgr (/dev/llm IPC, Cores 1-3)..."
./neutrino-llm-resmgr --nemotron "${MODEL_PATH}" --ctx 2048 --threads 3 --max-tokens 16 --runmask 0x0e \
    > "${SHM_DIR}/resmgr.log" 2>&1 &
RESMGR_PID=$!

i=0
while [ ! -e /dev/llm/ctl ] && [ "${i}" -lt 15 ]; do
    sleep 1
    i=$((i + 1))
done
if [ ! -e /dev/llm/ctl ]; then
    echo "ERROR: /dev/llm/ctl did not appear within 15s."
    cp -f "${SHM_DIR}/resmgr.log" "${OUT_DIR}/resmgr.log" 2>/dev/null || true
    tail -n 20 "${SHM_DIR}/resmgr.log" 2>/dev/null || true
    kill -INT "${RESMGR_PID}" 2>/dev/null || true
    wait "${RESMGR_PID}" 2>/dev/null || true
    exit 1
fi
sleep 1

echo "preload nemotron" > /dev/llm/ctl
echo "Waiting for Nemotron preload to complete (up to 60s)..."
IPC_READY=0
i=0
while [ "${i}" -lt 60 ]; do
    if grep -q '"active_model":"nemotron"' /dev/llm/status 2>/dev/null; then
        IPC_READY=1
        break
    fi
    sleep 1
    i=$((i + 1))
done
if [ "${IPC_READY}" -ne 1 ]; then
    echo "ERROR: neutrino-llm-resmgr did not finish loading nemotron within 60s."
    cat /dev/llm/status > "${OUT_DIR}/ipc_status.json" 2>/dev/null || true
    cp -f "${SHM_DIR}/resmgr.log" "${OUT_DIR}/resmgr.log" 2>/dev/null || true
    tail -n 20 "${SHM_DIR}/resmgr.log" 2>/dev/null || true
    kill -INT "${RESMGR_PID}" 2>/dev/null || true
    wait "${RESMGR_PID}" 2>/dev/null || true
    exit 1
fi
sleep 1
cat /dev/llm/status > "${SHM_DIR}/ipc_status.json"
pidin info > "${SHM_DIR}/ipc_pidin.txt"

# Keep all active-window logs in /dev/shmem to avoid SD-card block I/O IRQs on Core 0.
./qnx-http-client --mode ipc --device /dev/llm/nemotron-json --count 4 --interval-ms 250 \
    > "${SHM_DIR}/ipc_client.log" 2>&1 &
CLIENT_PID=$!

./rt_watchdog --duration "${DURATION}" --prio 50 --runmask 0x01 \
    --csv "${SHM_DIR}/qnx_ipc_jitter.csv" > "${SHM_DIR}/ipc_watchdog.txt" 2>&1 || true
cat "${SHM_DIR}/ipc_watchdog.txt"

kill "${CLIENT_PID}" 2>/dev/null || true
wait "${CLIENT_PID}" 2>/dev/null || true
cat /dev/llm/status > "${SHM_DIR}/ipc_status.json" 2>/dev/null || true
kill -INT "${RESMGR_PID}" 2>/dev/null || true
wait "${RESMGR_PID}" 2>/dev/null || true

cp -f "${SHM_DIR}/resmgr.log" "${SHM_DIR}/ipc_client.log" \
      "${SHM_DIR}/ipc_status.json" "${SHM_DIR}/ipc_pidin.txt" \
      "${SHM_DIR}/qnx_ipc_jitter.csv" "${SHM_DIR}/ipc_watchdog.txt" \
      "${OUT_DIR}/"
sleep 2

# --- Architecture B: HTTP/REST llama-server over QNX io-sock TCP loopback ---
echo ""
echo "[2/2] Starting Architecture B: llama-server (HTTP 127.0.0.1:8080 over io-sock)..."
./llama-server -m "${MODEL_PATH}" --host 127.0.0.1 --port 8080 -t 3 -c 2048 -n 16 --parallel 1 \
    > "${SHM_DIR}/llama_server.log" 2>&1 &
SERVER_PID=$!
echo "Waiting for llama-server GET /health == 200 OK (up to 90s)..."
HTTP_READY=0
i=0
while [ "${i}" -lt 90 ]; do
    if ./qnx-http-client --health --host 127.0.0.1 --port 8080 >/dev/null 2>&1; then
        HTTP_READY=1
        break
    fi
    if ! kill -0 "${SERVER_PID}" 2>/dev/null; then
        echo "ERROR: llama-server exited prematurely. Tail of llama_server.log:"
        cp -f "${SHM_DIR}/llama_server.log" "${OUT_DIR}/llama_server.log" 2>/dev/null || true
        tail -n 30 "${SHM_DIR}/llama_server.log" 2>/dev/null || true
        exit 1
    fi
    sleep 1
    i=$((i + 1))
done
if [ "${HTTP_READY}" -ne 1 ]; then
    echo "ERROR: llama-server /health did not return 200 OK within 90s. Tail of llama_server.log:"
    cp -f "${SHM_DIR}/llama_server.log" "${OUT_DIR}/llama_server.log" 2>/dev/null || true
    tail -n 30 "${SHM_DIR}/llama_server.log" 2>/dev/null || true
    kill -INT "${SERVER_PID}" 2>/dev/null || true
    wait "${SERVER_PID}" 2>/dev/null || true
    exit 1
fi
sleep 1
pidin info > "${SHM_DIR}/http_pidin.txt"

./qnx-http-client --mode http --host 127.0.0.1 --port 8080 --count 4 --n-predict 16 --interval-ms 250 \
    > "${SHM_DIR}/http_client.log" 2>&1 &
CLIENT_PID=$!

./rt_watchdog --duration "${DURATION}" --prio 50 --runmask 0x01 \
    --csv "${SHM_DIR}/qnx_http_jitter.csv" > "${SHM_DIR}/http_watchdog.txt" 2>&1 || true
cat "${SHM_DIR}/http_watchdog.txt"

kill "${CLIENT_PID}" 2>/dev/null || true
wait "${CLIENT_PID}" 2>/dev/null || true
kill -INT "${SERVER_PID}" 2>/dev/null || true
wait "${SERVER_PID}" 2>/dev/null || true

cp -f "${SHM_DIR}/llama_server.log" "${SHM_DIR}/http_client.log" \
      "${SHM_DIR}/http_pidin.txt" "${SHM_DIR}/qnx_http_jitter.csv" \
      "${SHM_DIR}/http_watchdog.txt" "${OUT_DIR}/"

echo ""
echo "============================================================"
echo " Benchmark Complete. Results saved in ${OUT_DIR}/"
echo "   - qnx_ipc_jitter.csv  & ipc_client.log"
echo "   - qnx_http_jitter.csv & http_client.log"
echo "============================================================"
