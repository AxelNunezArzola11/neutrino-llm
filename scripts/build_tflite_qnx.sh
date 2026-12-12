#!/usr/bin/env bash
# Cross-compile TensorFlow Lite C API (libtensorflowlite_c.so) for QNX 8.0 aarch64le (ARMv8.0-A).
# Pinned to upstream TensorFlow v2.17.1 (no forks).
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TF_DIR="${REPO_ROOT}/third_party/tensorflow"
BUILD_DIR="${REPO_ROOT}/build-tflite"
TF_TAG="${TF_TAG:-v2.17.1}"

if [[ -z "${QNX_HOST:-}" || -z "${QNX_TARGET:-}" ]]; then
    if [[ -f "${HOME}/qnx800/qnxsdp-env.sh" ]]; then
        # shellcheck disable=SC1091
        source "${HOME}/qnx800/qnxsdp-env.sh"
    else
        echo "ERROR: QNX_HOST / QNX_TARGET not set. Source ~/qnx800/qnxsdp-env.sh first." >&2
        exit 1
    fi
fi

TOOLCHAIN_FILE="${QNX_TOOLCHAIN_FILE:-}"
if [[ -z "${TOOLCHAIN_FILE}" ]]; then
    for cand in "${HOME}/.vscode/extensions/qnx.qnx-vscode-"*/cmake-toolchains/aarch64le.cmake; do
        if [[ -f "${cand}" ]]; then
            TOOLCHAIN_FILE="${cand}"
            break
        fi
    done
fi
if [[ -z "${TOOLCHAIN_FILE}" || ! -f "${TOOLCHAIN_FILE}" ]]; then
    mkdir -p "${BUILD_DIR}"
    TOOLCHAIN_FILE="${BUILD_DIR}/qnx-aarch64le.toolchain.cmake"
    cat > "${TOOLCHAIN_FILE}" <<'EOF'
set(CMAKE_SYSTEM_NAME QNX)
set(CMAKE_SYSTEM_PROCESSOR aarch64le)
set(CMAKE_C_COMPILER qcc)
set(CMAKE_C_COMPILER_TARGET gcc_ntoaarch64le)
set(CMAKE_CXX_COMPILER q++)
set(CMAKE_CXX_COMPILER_TARGET gcc_ntoaarch64le_cxx)
EOF
fi

if [[ ! -d "${TF_DIR}" ]]; then
    echo "[build_tflite_qnx] Shallow-cloning upstream TensorFlow ${TF_TAG}..."
    git clone --depth 1 --branch "${TF_TAG}" https://github.com/tensorflow/tensorflow.git "${TF_DIR}"
fi

echo "[build_tflite_qnx] Configuring libtensorflowlite_c.so for QNX 8.0 aarch64le (ARMv8.0-A)..."
cmake -S "${TF_DIR}/tensorflow/lite/c" \
      -B "${BUILD_DIR}" \
      -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN_FILE}" \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_FLAGS="-march=armv8-a -mtune=cortex-a72 -O3 -D_QNX_SOURCE" \
      -DCMAKE_CXX_FLAGS="-march=armv8-a -mtune=cortex-a72 -O3 -D_QNX_SOURCE" \
      -DCMAKE_SHARED_LINKER_FLAGS="-lm" \
      -DTFLITE_ENABLE_XNNPACK=OFF \
      -DTFLITE_ENABLE_RUY=OFF \
      -DTFLITE_ENABLE_GPU=OFF \
      -DTFLITE_ENABLE_MMAP=OFF \
      -DBUILD_SHARED_LIBS=ON

echo "[build_tflite_qnx] Building tensorflowlite_c..."
cmake --build "${BUILD_DIR}" -j"$(nproc)" --target tensorflowlite_c

LIB_PATH="${BUILD_DIR}/libtensorflowlite_c.so"
if [[ ! -f "${LIB_PATH}" ]]; then
    echo "ERROR: Expected ${LIB_PATH} was not produced." >&2
    exit 1
fi

echo "[build_tflite_qnx] Running ntoaarch64-objdump ISA audit on ${LIB_PATH}..."
BAD_COUNT="$(ntoaarch64-objdump -d "${LIB_PATH}" \
    | grep -E '\b(sdot|udot|smmla|ummla|fmmla|bfmmla|rdvl|addvl)\b' | wc -l || true)"
if [[ "${BAD_COUNT}" -ne 0 ]]; then
    echo "FAIL: Found ${BAD_COUNT} disallowed ARMv8.2+/SVE opcodes in ${LIB_PATH}!" >&2
    exit 1
fi
echo "[build_tflite_qnx] PASS: 0 disallowed ARMv8.2+/SVE opcodes in libtensorflowlite_c.so."
ls -lh "${LIB_PATH}"
