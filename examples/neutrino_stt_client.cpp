// Out-of-process Offline Voice STT Client (whisper.cpp -> /dev/llm/*) for QNX 8.0.
// Built in isolated build-whisper/ directory via scripts/build_whisper_qnx.sh to avoid
// ggml symbol collisions with llama.cpp.
// Reads a 16 kHz mono 16-bit PCM WAV file, transcribes offline on Cores 1-3, and pipes
// the transcribed command directly into /dev/llm/gemma or /dev/llm/nemotron-json.

#ifndef _QNX_SOURCE
#define _QNX_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>

#include "whisper.h"

namespace {

void pin_off_core0(int cpu_id) {
    const int num_cpus = _syspage_ptr->num_cpu;
    if (num_cpus <= 1 || cpu_id < 0 || cpu_id >= num_cpus) {
        return;
    }
    const int rsize = RMSK_SIZE(num_cpus);
    std::vector<uint8_t> buf(
        sizeof(struct _thread_runmask) + 2U * static_cast<size_t>(rsize) * sizeof(unsigned), 0);
    auto * rmask = reinterpret_cast<struct _thread_runmask *>(buf.data());
    rmask->size = rsize;
    unsigned * runp = reinterpret_cast<unsigned *>(rmask + 1);
    unsigned * inheritp = runp + rsize;
    RMSK_SET(cpu_id, runp);
    RMSK_SET(cpu_id, inheritp);
    (void)ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT, rmask);
}

// Minimal zero-dependency 16 kHz mono 16-bit PCM WAV reader.
bool load_wav_pcm16_mono(const std::string & path, std::vector<float> & pcmf32) {
    FILE * fp = fopen(path.c_str(), "rb");
    if (fp == nullptr) {
        fprintf(stderr, "[stt_client] Failed to open WAV %s: %s\n", path.c_str(), strerror(errno));
        return false;
    }
    uint8_t hdr[44]{};
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr) ||
        memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
        fprintf(stderr, "[stt_client] Invalid RIFF/WAVE header in %s\n", path.c_str());
        fclose(fp);
        return false;
    }

    // Locate "data" chunk cleanly even if extra metadata chunks precede it.
    fseek(fp, 12, SEEK_SET);
    uint32_t data_size = 0;
    while (!feof(fp)) {
        char chunk_id[4]{};
        uint32_t chunk_sz = 0;
        if (fread(chunk_id, 1, 4, fp) != 4 || fread(&chunk_sz, 4, 1, fp) != 1) {
            break;
        }
        if (memcmp(chunk_id, "data", 4) == 0) {
            data_size = chunk_sz;
            break;
        }
        fseek(fp, static_cast<long>(chunk_sz), SEEK_CUR);
    }

    if (data_size == 0) {
        fprintf(stderr, "[stt_client] No PCM data chunk found in %s\n", path.c_str());
        fclose(fp);
        return false;
    }

    const size_t n_samples = data_size / sizeof(int16_t);
    std::vector<int16_t> raw(n_samples);
    const size_t got = fread(raw.data(), sizeof(int16_t), n_samples, fp);
    fclose(fp);

    pcmf32.resize(got);
    for (size_t i = 0; i < got; ++i) {
        pcmf32[i] = static_cast<float>(raw[i]) / 32768.0f;
    }
    return !pcmf32.empty();
}

bool send_to_dev_llm(const std::string & dev_path, const std::string & prompt, std::string & reply) {
    const int wfd = open(dev_path.c_str(), O_WRONLY);
    if (wfd < 0) {
        fprintf(stderr, "[stt_client] open(%s, O_WRONLY) failed: %s\n",
                dev_path.c_str(), strerror(errno));
        return false;
    }
    const ssize_t wr = write(wfd, prompt.data(), prompt.size());
    const int wr_err = errno;
    close(wfd);
    if (wr < 0) {
        fprintf(stderr, "[stt_client] write(%s) failed: %s\n",
                dev_path.c_str(), strerror(wr_err));
        return false;
    }

    const int rfd = open(dev_path.c_str(), O_RDONLY);
    if (rfd < 0) {
        fprintf(stderr, "[stt_client] open(%s, O_RDONLY) failed: %s\n",
                dev_path.c_str(), strerror(errno));
        return false;
    }
    reply.clear();
    char buf[256];
    for (;;) {
        const ssize_t n = read(rfd, buf, sizeof(buf));
        if (n > 0) {
            reply.append(buf, static_cast<size_t>(n));
        } else {
            break;
        }
    }
    close(rfd);
    return !reply.empty();
}

void print_usage(const char * prog) {
    fprintf(stderr,
            "Usage: %s --model <ggml-tiny.en-q5_0.bin> --wav <16khz_mono.wav> [options]\n"
            "  --target <dev>     Target /dev/llm endpoint (default: /dev/llm/gemma)\n"
            "  --threads <n>      Whisper CPU threads (default: 2)\n"
            "  --cpu <id>         Pin off Core 0 (default: 2)\n",
            prog);
}

} // namespace

int main(int argc, char ** argv) {
    std::string model_path;
    std::string wav_path;
    std::string target_dev = "/dev/llm/gemma";
    int n_threads = 2;
    int cpu_id = 2;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--model" && i + 1 < argc) {
            model_path = argv[++i];
        } else if (arg == "--wav" && i + 1 < argc) {
            wav_path = argv[++i];
        } else if (arg == "--target" && i + 1 < argc) {
            target_dev = argv[++i];
        } else if (arg == "--threads" && i + 1 < argc) {
            n_threads = atoi(argv[++i]);
        } else if (arg == "--cpu" && i + 1 < argc) {
            cpu_id = atoi(argv[++i]);
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown option: %s\n", arg.c_str());
            print_usage(argv[0]);
            return 1;
        }
    }

    if (model_path.empty() || wav_path.empty()) {
        print_usage(argv[0]);
        return 1;
    }

    pin_off_core0(cpu_id);

    std::vector<float> pcmf32;
    if (!load_wav_pcm16_mono(wav_path, pcmf32)) {
        return 1;
    }

    struct whisper_context_params cparams = whisper_context_default_params();
    cparams.use_gpu = false;
    struct whisper_context * wctx = whisper_init_from_file_with_params(model_path.c_str(), cparams);
    if (wctx == nullptr) {
        fprintf(stderr, "[stt_client] Failed to load whisper model: %s\n", model_path.c_str());
        return 1;
    }

    struct whisper_full_params wparams = whisper_full_default_params(WHISPER_SAMPLING_GREEDY);
    wparams.n_threads = n_threads;
    wparams.print_progress = false;
    wparams.print_realtime = false;
    wparams.print_timestamps = false;
    wparams.language = "en";

    if (whisper_full(wctx, wparams, pcmf32.data(), static_cast<int>(pcmf32.size())) != 0) {
        fprintf(stderr, "[stt_client] whisper_full failed\n");
        whisper_free(wctx);
        return 1;
    }

    std::string transcript;
    const int n_seg = whisper_full_n_segments(wctx);
    for (int i = 0; i < n_seg; ++i) {
        transcript.append(whisper_full_get_segment_text(wctx, i));
    }
    whisper_free(wctx);

    printf("[stt_client] Transcript: %s\n", transcript.c_str());
    const std::string prompt = "[VOICE_CMD]: \"" + transcript + "\"\n";
    printf("[stt_client] IPC write -> %s\n", target_dev.c_str());

    std::string reply;
    if (!send_to_dev_llm(target_dev, prompt, reply)) {
        return 1;
    }
    printf("[stt_client] Response <- %s:\n%s", target_dev.c_str(), reply.c_str());
    return 0;
}
