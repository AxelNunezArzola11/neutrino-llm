#!/usr/bin/env bash
# Reproducible one-command QNX 8.0 aarch64le build & ISA audit for Neutrino-LLM.
# Usage:
#   source <qnx800>/qnxsdp-env.sh
#   ./scripts/build_qnx.sh

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-${REPO_ROOT}/build}"
BUILD_TYPE="${BUILD_TYPE:-Release}"
UPSTREAM_DIR="${REPO_ROOT}/third_party/llama.cpp"
PATCH_FILE="${REPO_ROOT}/patches/qnx-aarch64.patch"

echo "[build_qnx] Repo root: ${REPO_ROOT}"

# 1. Verify QNX SDP 8.0 environment
if [[ -z "${QNX_HOST:-}" || -z "${QNX_TARGET:-}" ]]; then
    echo "[build_qnx] ERROR: QNX_HOST and/or QNX_TARGET are not set." >&2
    echo "[build_qnx] Run 'source <qnx800>/qnxsdp-env.sh' first." >&2
    exit 1
fi

for tool in qcc q++ ntoaarch64-objdump; do
    if ! command -v "${tool}" >/dev/null 2>&1; then
        echo "[build_qnx] ERROR: Required QNX tool '${tool}' not found in PATH." >&2
        echo "[build_qnx] Check QNX_HOST=${QNX_HOST} and re-source qnxsdp-env.sh." >&2
        exit 1
    fi
done

echo "[build_qnx] QNX_HOST=${QNX_HOST}"
echo "[build_qnx] QNX_TARGET=${QNX_TARGET}"

# 2. Ensure upstream llama.cpp is present
if [[ ! -f "${UPSTREAM_DIR}/CMakeLists.txt" ]]; then
    echo "[build_qnx] third_party/llama.cpp missing; running fetch_upstream.sh..."
    "${SCRIPT_DIR}/fetch_upstream.sh"
fi

# 3. Apply patches/qnx-aarch64.patch idempotently
if [[ -f "${PATCH_FILE}" ]]; then
    if git -C "${UPSTREAM_DIR}" apply --reverse --check "${PATCH_FILE}" >/dev/null 2>&1; then
        echo "[build_qnx] Patch ${PATCH_FILE##*/} already applied; skipping."
    else
        echo "[build_qnx] Applying ${PATCH_FILE##*/}..."
        git -C "${UPSTREAM_DIR}" apply --check "${PATCH_FILE}"
        git -C "${UPSTREAM_DIR}" apply "${PATCH_FILE}"
        echo "[build_qnx] Patch applied cleanly."
    fi
fi

# 4. Resolve QNX aarch64le toolchain file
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
set(CMAKE_ASM_COMPILER qcc -V${arch})
set(CMAKE_ASM_DEFINE_FLAG "-Wa,--defsym,")
set(CMAKE_RANLIB $ENV{QNX_HOST}/usr/bin/nto${ntoarch}-ranlib CACHE PATH "QNX ranlib" FORCE)
set(CMAKE_AR $ENV{QNX_HOST}/usr/bin/nto${ntoarch}-ar CACHE PATH "QNX ar" FORCE)
EOF
    fi
fi
echo "[build_qnx] Toolchain: ${TOOLCHAIN_FILE}"

# 5. Configure CMake for BCM2711 ARMv8.0-A (aarch64le) with -O3 + NEON and build targets
cmake -S "${REPO_ROOT}" -B "${BUILD_DIR}" \
    -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN_FILE}" \
    -DCMAKE_BUILD_TYPE="${BUILD_TYPE}" \
    -DGGML_NATIVE=OFF \
    -DCMAKE_C_FLAGS="-O3 -march=armv8-a+crc+simd" \
    -DCMAKE_CXX_FLAGS="-O3 -march=armv8-a+crc+simd"

TARGETS=(neutrino-llm-resmgr rt_watchdog rt_control_client neutrino-vision-bridge qnx-http-client)
if [[ -f "${REPO_ROOT}/third_party/qnx-sensor/lib/libcamapi.so" ]]; then
    TARGETS+=(neutrino-vision-hud)
fi

cmake --build "${BUILD_DIR}" --target "${TARGETS[@]}" -j"$(nproc)"

# 6. Static ISA audit across all QNX binaries (must contain 0 ARMv8.2+/SVE opcodes)
for bin in "${TARGETS[@]}"; do
    echo "[build_qnx] Running ntoaarch64-objdump ISA audit on ${BUILD_DIR}/${bin}..."
    DISALLOWED_OPCODES="$(ntoaarch64-objdump -d "${BUILD_DIR}/${bin}" | grep -E '\b(sdot|udot|smmla|ummla|fmmla|bfmmla|rdvl|addvl)\b' || true)"
    if [[ -n "${DISALLOWED_OPCODES}" ]]; then
        echo "[build_qnx] ERROR: Disallowed ARMv8.2+/SVE opcodes detected in ${bin}:" >&2
        echo "${DISALLOWED_OPCODES}" | head -n 20 >&2
        exit 1
    fi
    echo "[build_qnx] PASS: 0 disallowed ARMv8.2+/SVE opcodes in ${bin}."
done

echo "[build_qnx] Built binaries:"
for bin in "${TARGETS[@]}"; do
    ls -lh "${BUILD_DIR}/${bin}"
done
