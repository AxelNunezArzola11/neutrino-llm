// Zero-dependency C++17 Vision / Occupancy Sensor Bridge for QNX 8.0.
// Reads a binary PPM (P6) frame (or synthetic depth scene if --ppm is omitted),
// computes deterministic obstacle bounding box / lane / clearance distance,
// and pipes compact scene telemetry over POSIX IPC to /dev/llm/nemotron-json.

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
#include <cctype>
#include <string>
#include <vector>

namespace {

struct PpmImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgb;
};

struct ObstacleDetection {
    bool found = false;
    int min_x = 0;
    int max_x = 0;
    int min_y = 0;
    int max_y = 0;
    const char * lane = "clear";
    float dist_m = 5.0f;
};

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

bool read_ppm_token(FILE * fp, std::string & tok) {
    tok.clear();
    int c = 0;
    while ((c = fgetc(fp)) != EOF) {
        if (c == '#') {
            while ((c = fgetc(fp)) != EOF && c != '\n') {
            }
            continue;
        }
        if (!std::isspace(static_cast<unsigned char>(c))) {
            tok.push_back(static_cast<char>(c));
            break;
        }
    }
    if (tok.empty()) {
        return false;
    }
    while ((c = fgetc(fp)) != EOF && !std::isspace(static_cast<unsigned char>(c))) {
        tok.push_back(static_cast<char>(c));
    }
    return true;
}

bool load_ppm_p6(const std::string & path, PpmImage & img) {
    FILE * fp = fopen(path.c_str(), "rb");
    if (fp == nullptr) {
        fprintf(stderr, "[vision_bridge] Failed to open %s: %s\n", path.c_str(), strerror(errno));
        return false;
    }
    std::string magic, w_str, h_str, max_str;
    if (!read_ppm_token(fp, magic) || magic != "P6" ||
        !read_ppm_token(fp, w_str) || !read_ppm_token(fp, h_str) || !read_ppm_token(fp, max_str)) {
        fprintf(stderr, "[vision_bridge] Invalid PPM P6 header in %s\n", path.c_str());
        fclose(fp);
        return false;
    }
    img.width = atoi(w_str.c_str());
    img.height = atoi(h_str.c_str());
    if (img.width <= 0 || img.height <= 0 || img.width > 4096 || img.height > 4096) {
        fclose(fp);
        return false;
    }
    const size_t nbytes = static_cast<size_t>(img.width) * static_cast<size_t>(img.height) * 3U;
    img.rgb.resize(nbytes);
    const size_t got = fread(img.rgb.data(), 1, nbytes, fp);
    fclose(fp);
    return got == nbytes;
}

// Detect high-contrast / warm-colored foreground obstacle region in the lower-central ROI.
ObstacleDetection detect_obstacle(const PpmImage & img) {
    ObstacleDetection det{};
    det.min_x = img.width;
    det.min_y = img.height;
    det.max_x = -1;
    det.max_y = -1;

    size_t hits = 0;
    const int y_start = img.height / 3;
    for (int y = y_start; y < img.height; ++y) {
        for (int x = 0; x < img.width; ++x) {
            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(img.width) +
                                static_cast<size_t>(x)) * 3U;
            const uint8_t r = img.rgb[idx + 0];
            const uint8_t g = img.rgb[idx + 1];
            const uint8_t b = img.rgb[idx + 2];
            // Foreground obstacle heuristic: bright red/orange or high-intensity close-range mask.
            if (r > 180 && (r - g > 60) && (r - b > 60)) {
                det.min_x = std::min(det.min_x, x);
                det.max_x = std::max(det.max_x, x);
                det.min_y = std::min(det.min_y, y);
                det.max_y = std::max(det.max_y, y);
                ++hits;
            }
        }
    }

    if (hits >= 16U && det.max_x >= det.min_x && det.max_y >= det.min_y) {
        det.found = true;
        const int cx = (det.min_x + det.max_x) / 2;
        if (cx < img.width / 3) {
            det.lane = "left";
        } else if (cx > (2 * img.width) / 3) {
            det.lane = "right";
        } else {
            det.lane = "center";
        }
        const float box_h_frac =
            static_cast<float>(det.max_y - det.min_y + 1) / static_cast<float>(img.height);
        det.dist_m = std::max(0.3f, std::min(5.0f, 0.35f / std::max(0.05f, box_h_frac)));
    }
    return det;
}

bool query_dev_llm(const std::string & dev_path, const std::string & prompt, std::string & reply) {
    const int wfd = open(dev_path.c_str(), O_WRONLY);
    if (wfd < 0) {
        fprintf(stderr, "[vision_bridge] open(%s, O_WRONLY) failed: %s\n",
                dev_path.c_str(), strerror(errno));
        return false;
    }
    const ssize_t wr = write(wfd, prompt.data(), prompt.size());
    const int wr_err = errno;
    close(wfd);
    if (wr < 0) {
        fprintf(stderr, "[vision_bridge] write(%s) failed: %s\n",
                dev_path.c_str(), strerror(wr_err));
        return false;
    }

    const int rfd = open(dev_path.c_str(), O_RDONLY);
    if (rfd < 0) {
        fprintf(stderr, "[vision_bridge] open(%s, O_RDONLY) failed: %s\n",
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
            "Usage: %s [options]\n"
            "  --ppm <path.ppm>      Input binary PPM (P6) frame (optional; uses synthetic frame if omitted)\n"
            "  --target <dev>        Target /dev/llm node (default: /dev/llm/nemotron-json)\n"
            "  --cpu <id>            Pin off Core 0 (default: 2)\n",
            prog);
}

} // namespace

int main(int argc, char ** argv) {
    std::string ppm_path;
    std::string target_dev = "/dev/llm/nemotron-json";
    int cpu_id = 2;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--ppm" && i + 1 < argc) {
            ppm_path = argv[++i];
        } else if (arg == "--target" && i + 1 < argc) {
            target_dev = argv[++i];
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

    pin_off_core0(cpu_id);

    ObstacleDetection det{};
    if (!ppm_path.empty()) {
        PpmImage img{};
        if (!load_ppm_p6(ppm_path, img)) {
            return 1;
        }
        det = detect_obstacle(img);
        printf("[vision_bridge] Processed %s (%dx%d): found=%s lane=%s dist=%.1fm\n",
               ppm_path.c_str(), img.width, img.height,
               det.found ? "true" : "false", det.lane, det.dist_m);
    } else {
        det.found = true;
        det.lane = "center";
        det.dist_m = 0.6f;
        printf("[vision_bridge] Synthetic depth frame: found=true lane=%s dist=%.1fm\n",
               det.lane, det.dist_m);
    }

    char prompt[192];
    if (det.found) {
        snprintf(prompt, sizeof(prompt),
                 "Obstacle: person dist=%.1fm lane=%s. JSON action:",
                 det.dist_m, det.lane);
    } else {
        snprintf(prompt, sizeof(prompt),
                 "Obstacle: none dist=5.0m lane=clear. JSON action:");
    }

    printf("[vision_bridge] IPC write -> %s: %s\n", target_dev.c_str(), prompt);
    std::string reply;
    if (!query_dev_llm(target_dev, prompt, reply)) {
        return 1;
    }
    printf("[vision_bridge] Tactical decision <- %s: %s", target_dev.c_str(), reply.c_str());
    return 0;
}
