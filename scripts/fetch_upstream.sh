#!/usr/bin/env bash
# Fetch pinned upstream llama.cpp (>= b12778) into third_party/llama.cpp
# and apply QNX aarch64le patches cleanly without maintaining a fork.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
UPSTREAM_URL="https://github.com/ggml-org/llama.cpp.git"
# Pinned immutable upstream release tag (>= b12778)
LLAMA_TAG="${LLAMA_TAG:-b12911}"
TARGET_DIR="${REPO_ROOT}/third_party/llama.cpp"
PATCH_FILE="${REPO_ROOT}/patches/qnx-aarch64.patch"

echo "[fetch_upstream] Repo root: ${REPO_ROOT}"
echo "[fetch_upstream] Pinned tag: ${LLAMA_TAG}"

if [[ -d "${TARGET_DIR}/.git" ]]; then
    echo "[fetch_upstream] Updating existing ${TARGET_DIR} to ${LLAMA_TAG}..."
    git -C "${TARGET_DIR}" fetch --depth 1 origin "refs/tags/${LLAMA_TAG}:refs/tags/${LLAMA_TAG}"
    git -C "${TARGET_DIR}" reset --hard "tags/${LLAMA_TAG}"
    git -C "${TARGET_DIR}" clean -fdx
else
    rm -rf "${TARGET_DIR}"
    mkdir -p "$(dirname "${TARGET_DIR}")"
    echo "[fetch_upstream] Cloning ${UPSTREAM_URL} at ${LLAMA_TAG}..."
    git clone --depth 1 --branch "${LLAMA_TAG}" "${UPSTREAM_URL}" "${TARGET_DIR}"
fi

echo "[fetch_upstream] Upstream HEAD: $(git -C "${TARGET_DIR}" rev-parse HEAD) (${LLAMA_TAG})"

if [[ -f "${PATCH_FILE}" ]]; then
    echo "[fetch_upstream] Applying ${PATCH_FILE}..."
    git -C "${TARGET_DIR}" apply --check "${PATCH_FILE}"
    git -C "${TARGET_DIR}" apply "${PATCH_FILE}"
    echo "[fetch_upstream] Patch applied cleanly."
else
    echo "[fetch_upstream] No patch file at ${PATCH_FILE} yet; leaving upstream tree unpatched."
fi
