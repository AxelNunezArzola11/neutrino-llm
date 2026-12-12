#!/usr/bin/env bash
# Cross-compile upstream llama-server from third_party/llama.cpp for QNX 8.0 aarch64le
# (ARMv8.0-A, linking -lsocket, 0 disallowed ARMv8.2+/SVE opcodes) in an isolated build dir.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
UPSTREAM_DIR="${REPO_ROOT}/third_party/llama.cpp"
BUILD_DIR="${REPO_ROOT}/build-llama-server"

if [[ -z "${QNX_HOST:-}" || -z "${QNX_TARGET:-}" ]]; then
    echo "[build_llama_server_qnx] ERROR: Source <qnx800>/qnxsdp-env.sh first." >&2
    exit 1
fi

if [[ ! -f "${UPSTREAM_DIR}/CMakeLists.txt" ]]; then
    "${REPO_ROOT}/scripts/fetch_upstream.sh"
fi

TOOLCHAIN_FILE="${QNX_TOOLCHAIN_FILE:-}"
if [[ -z "${TOOLCHAIN_FILE}" ]]; then
    VSCODE_TC="$(find "${HOME}/.vscode/extensions" -maxdepth 3 -path '*/qnx.qnx-vscode-*/cmake-toolchains/aarch64le.cmake' 2>/dev/null | sort -V | tail -n 1 || true)"
    if [[ -n "${VSCODE_TC}" && -f "${VSCODE_TC}" ]]; then
        TOOLCHAIN_FILE="${VSCODE_TC}"
    else
        mkdir -p "${BUILD_DIR}"
        TOOLCHAIN_FILE="${BUILD_DIR}/qnx-aarch64le.toolchain.cmake"
        cat > "${TOOLCHAIN_FILE}" <<'EOF'
set(CMAKE_SYSTEM_NAME QNX)
set(arch gcc_ntoaarch64le)
set(ntoarch aarch64)
set(QNX_PROCESSOR aarch64le)
set(CMAKE_SYSTEM_PROCESSOR aarch64le)
set(CMAKE_C_COMPILER qcc)
set(CMAKE_C_COMPILER_TARGET ${arch})
set(CMAKE_CXX_COMPILER q++)
set(CMAKE_CXX_COMPILER_TARGET ${arch})
set(CMAKE_RANLIB $ENV{QNX_HOST}/usr/bin/nto${ntoarch}-ranlib CACHE PATH "" FORCE)
set(CMAKE_AR $ENV{QNX_HOST}/usr/bin/nto${ntoarch}-ar CACHE PATH "" FORCE)
EOF
    fi
fi

echo "[build_llama_server_qnx] Configuring llama-server for QNX 8.0 aarch64le (ARMv8.0-A)..."
cmake -S "${UPSTREAM_DIR}" -B "${BUILD_DIR}" \
    -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN_FILE}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED_LIBS=OFF \
    -DGGML_NATIVE=OFF \
    -DCMAKE_C_FLAGS="-O3 -march=armv8-a+crc+simd" \
    -DCMAKE_CXX_FLAGS="-O3 -march=armv8-a+crc+simd" \
    -DGGML_CPU_ALL_VARIANTS=OFF \
    -DGGML_CPU_KLEIDIAI=OFF \
    -DGGML_CPU_ARM_ARCH=armv8-a \
    -DGGML_OPENMP=OFF \
    -DLLAMA_BUILD_COMMON=ON \
    -DLLAMA_BUILD_TOOLS=ON \
    -DLLAMA_BUILD_SERVER=ON \
    -DLLAMA_BUILD_TESTS=OFF \
    -DLLAMA_BUILD_EXAMPLES=OFF \
    -DLLAMA_CURL=OFF \
    -DLLAMA_OPENSSL=OFF \
    -DCMAKE_EXE_LINKER_FLAGS="-lsocket -Wl,-z,stack-size=8388608"

cmake --build "${BUILD_DIR}" --target llama-server -j"$(nproc)"

SERVER_BIN="${BUILD_DIR}/bin/llama-server"
echo "[build_llama_server_qnx] Running ntoaarch64-objdump ISA audit on ${SERVER_BIN}..."
DISALLOWED="$(ntoaarch64-objdump -d "${SERVER_BIN}" | grep -E '\b(sdot|udot|smmla|ummla|fmmla|bfmmla|rdvl|addvl)\b' || true)"
if [[ -n "${DISALLOWED}" ]]; then
    echo "[build_llama_server_qnx] ERROR: Disallowed ARMv8.2+/SVE opcodes detected!" >&2
    exit 1
fi
echo "[build_llama_server_qnx] PASS: 0 disallowed ARMv8.2+/SVE opcodes in llama-server."
ls -lh "${SERVER_BIN}"
