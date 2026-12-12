#!/bin/sh
# Neutrino-LLM Day-1 Target Diagnostic Script (QNX 8.0 / bcm2711-rpi4)
# Run directly on the QNX Raspberry Pi 4 target (via ssh or serial console).
# Captures hardware specs, memory visibility, filesystem capabilities, and apk
# llama.cpp baseline behavior/limitations.

set -eu

OUT_FILE="${1:-day1_diag_report.txt}"

{
    echo "========================================"
    echo " Neutrino-LLM Day-1 QNX Target Diagnostic"
    echo " Date: $(date -u '+%Y-%m-%dT%H:%M:%SZ' 2>/dev/null || date)"
    echo "========================================"
    echo ""

    echo "--- 1. OS & Architecture (uname -a) ---"
    uname -a || true
    echo ""

    echo "--- 2. Memory & CPU Topology (pidin info) ---"
    pidin info || true
    echo ""

    echo "--- 3. Filesystem Layout & >2GB GGUF Support (df -h) ---"
    df -h || true
    echo "Note: GGUF Q4_K_M models (~2.5 GB) require a qnx6 (or ext2/exfat) partition, not FAT32."
    echo ""

    echo "--- 4. Existing QNX apk llama.cpp Package Check ---"
    if command -v apk >/dev/null 2>&1; then
        echo "apk search llama.cpp:"
        apk search llama.cpp 2>&1 || true
        echo ""
        echo "apk info -a llama.cpp:"
        apk info -a llama.cpp 2>&1 || true
        echo ""
        echo "apk info -L llama.cpp-libs:"
        apk info -L llama.cpp-libs 2>&1 || true
    else
        echo "apk not installed or not in PATH."
    fi
    echo ""

    echo "--- 5. Documented apk llama.cpp Limitations on BCM2711 (rpi4) ---"
    if command -v llama-cli >/dev/null 2>&1; then
        echo "Found llama-cli at: $(command -v llama-cli)"
        echo "Checking linked libraries (ldd / objdump):"
        ldd "$(command -v llama-cli)" 2>&1 || true
        echo "Run smoke test if a GGUF path is passed in TEST_GGUF:"
        if [ -n "${TEST_GGUF:-}" ] && [ -f "${TEST_GGUF}" ]; then
            echo "Testing llama-cli -m ${TEST_GGUF} -p 'Hello' -n 8 --no-mmap ..."
            llama-cli -m "${TEST_GGUF}" -p "Hello" -n 8 --no-mmap 2>&1 || echo "FAILED with exit code $?"
        else
            echo "Set TEST_GGUF=/path/to/model.gguf to run live SIGILL / stack-size probe."
        fi
    else
        echo "llama-cli not installed on target."
        echo "Known gaps motivating Neutrino-LLM:"
        echo "  1. No native /dev/llm QNX Resource Manager IPC (only CLI / HTTP llama-server)."
        echo "  2. Default QNX pthread worker stack is 256 KB (risks SIGSEGV on deep graphs)."
        echo "  3. BCM2711 Cortex-A72 is strictly ARMv8.0-A NEON (no sdot/udot/i8mm/SVE)."
    fi
    echo ""
    echo "========================================"
    echo " End of Day-1 Diagnostic"
    echo "========================================"
} | tee "${OUT_FILE}"

echo "Saved Day-1 diagnostic report to: ${OUT_FILE}"
