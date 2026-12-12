#!/usr/bin/env bash
# Out-of-process QNX 8.0 aarch64le build for whisper.cpp + neutrino-stt-client.
# Builds in isolated build-whisper/ to avoid ggml symbol collisions with llama.cpp.
# Usage:
#   source <qnx800>/qnxsdp-env.sh
#   ./scripts/build_whisper_qnx.sh

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
WHISPER_TAG="${WHISPER_TAG:-v1.7.5}"
WHISPER_DIR="${REPO_ROOT}/third_party/whisper.cpp"
BUILD_DIR="${REPO_ROOT}/build-whisper"

if [[ -z "${QNX_HOST:-}" || -z "${QNX_TARGET:-}" ]]; then
    echo "[build_whisper_qnx] ERROR: Source <qnx800>/qnxsdp-env.sh first." >&2
    exit 1
fi

if [[ ! -d "${WHISPER_DIR}/.git" ]]; then
    mkdir -p "$(dirname "${WHISPER_DIR}")"
    echo "[build_whisper_qnx] Cloning whisper.cpp ${WHISPER_TAG}..."
    git clone --depth 1 --branch "${WHISPER_TAG}" \
        https://github.com/ggml-org/whisper.cpp.git "${WHISPER_DIR}"
fi

# Resolve QNX aarch64le toolchain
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

echo "[build_whisper_qnx] Configuring whisper.cpp for ARMv8.0-A (aarch64le)..."
cmake -S "${WHISPER_DIR}" -B "${BUILD_DIR}" \
    -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN_FILE}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED_LIBS=OFF \
    -DGGML_NATIVE=OFF \
    -DGGML_CPU_ALL_VARIANTS=OFF \
    -DGGML_CPU_ARM_ARCH=armv8-a \
    -DGGML_OPENMP=OFF \
    -DWHISPER_BUILD_TESTS=OFF \
    -DWHISPER_BUILD_EXAMPLES=OFF

cmake --build "${BUILD_DIR}" --target whisper -j"$(nproc)"

echo "[build_whisper_qnx] Compiling neutrino-stt-client..."
q++ -Vgcc_ntoaarch64le -O3 -std=c++17 -D_QNX_SOURCE \
    -I"${WHISPER_DIR}/include" -I"${WHISPER_DIR}/ggml/include" \
    "${REPO_ROOT}/examples/neutrino_stt_client.cpp" \
    "${BUILD_DIR}/src/libwhisper.a" \
    "${BUILD_DIR}/ggml/src/libggml.a" \
    "${BUILD_DIR}/ggml/src/libggml-cpu.a" \
    "${BUILD_DIR}/ggml/src/libggml-base.a" \
    -Wl,-z,stack-size=8388608 \
    -o "${BUILD_DIR}/neutrino-stt-client"

echo "[build_whisper_qnx] Running ntoaarch64-objdump ISA audit..."
DISALLOWED="$(ntoaarch64-objdump -d "${BUILD_DIR}/neutrino-stt-client" | grep -E '\b(sdot|udot|smmla|ummla|fmmla|bfmmla|rdvl|addvl)\b' || true)"
if [[ -n "${DISALLOWED}" ]]; then
    echo "[build_whisper_qnx] ERROR: Disallowed ARMv8.2+/SVE opcodes detected!" >&2
    exit 1
fi
echo "[build_whisper_qnx] PASS: 0 disallowed ARMv8.2+/SVE opcodes in neutrino-stt-client."
ls -lh "${BUILD_DIR}/neutrino-stt-client"
