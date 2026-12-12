// Zero-dependency QNX 8.0 HTTP/REST vs. Native /dev/llm IPC Benchmark Client.
// Uses POSIX sockets (-lsocket) for HTTP POST /completion against llama-server on 127.0.0.1:8080,
// and standard POSIX open/write/read for /dev/llm/nemotron-json, pinned off Core 0 (CPU 3).

#ifndef _QNX_SOURCE
#define _QNX_SOURCE
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <sys/socket.h>
#include <sys/syspage.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>

namespace {

void pin_off_core0(int cpu_id) {
    const int num_cpus = _syspage_ptr->num_cpu;
    if (num_cpus <= 1) {
        return;
    }
    const int rsize = RMSK_SIZE(num_cpus);
    std::vector<uint8_t> buf(
        sizeof(struct _thread_runmask) + 2U * static_cast<size_t>(rsize) * sizeof(unsigned), 0);
    auto * rmask = reinterpret_cast<struct _thread_runmask *>(buf.data());
    rmask->size = rsize;
    unsigned * runp = reinterpret_cast<unsigned *>(rmask + 1);
    unsigned * inheritp = runp + rsize;
    if (cpu_id >= 1 && cpu_id < num_cpus) {
        RMSK_SET(cpu_id, runp);
        RMSK_SET(cpu_id, inheritp);
    } else {
        // Default: pin to Cores 1-3 (runmask 0x0e), strictly excluding Core 0.
        for (int c = 1; c < std::min(num_cpus, 4); ++c) {
            RMSK_SET(c, runp);
            RMSK_SET(c, inheritp);
        }
    }
    (void)ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT, rmask);
}

double monotonic_ms() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) * 1000.0 + static_cast<double>(ts.tv_nsec) * 1e-6;
}

bool check_http_health(const std::string & host, int port) {
    const int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        return false;
    }
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1 ||
        connect(sock, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        close(sock);
        return false;
    }
    const std::string req =
        "GET /health HTTP/1.1\r\n"
        "Host: " + host + ":" + std::to_string(port) + "\r\n"
        "Connection: close\r\n\r\n";
    if (send(sock, req.data(), req.size(), 0) <= 0) {
        close(sock);
        return false;
    }
    std::string resp;
    char buf[512];
    for (;;) {
        const ssize_t n = recv(sock, buf, sizeof(buf), 0);
        if (n > 0) {
            resp.append(buf, static_cast<size_t>(n));
        } else {
            break;
        }
    }
    close(sock);
    return resp.find("HTTP/1.1 200") == 0 || resp.find("HTTP/1.0 200") == 0;
}

bool run_http_request(const std::string & host, int port, int n_predict, size_t & out_bytes) {
    const int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        fprintf(stderr, "[qnx_http_client] socket() failed: %s\n", strerror(errno));
        fflush(stderr);
        return false;
    }

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        fprintf(stderr, "[qnx_http_client] invalid host %s\n", host.c_str());
        fflush(stderr);
        close(sock);
        return false;
    }

    if (connect(sock, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        fprintf(stderr, "[qnx_http_client] connect(%s:%d) failed: %s\n",
                host.c_str(), port, strerror(errno));
        fflush(stderr);
        close(sock);
        return false;
    }

    const std::string body =
        "{\"model\":\"local\",\"messages\":[{\"role\":\"user\","
        "\"content\":\"Reply with JSON: {\\\"status\\\":\\\"ok\\\"}\"}],"
        "\"max_tokens\":" + std::to_string(n_predict) + ",\"temperature\":0.0}";
    const std::string req =
        "POST /v1/chat/completions HTTP/1.1\r\n"
        "Host: " + host + ":" + std::to_string(port) + "\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: " + std::to_string(body.size()) + "\r\n"
        "Connection: close\r\n\r\n" + body;

    size_t sent = 0;
    while (sent < req.size()) {
        const ssize_t n = send(sock, req.data() + sent, req.size() - sent, 0);
        if (n <= 0) {
            close(sock);
            return false;
        }
        sent += static_cast<size_t>(n);
    }

    std::string resp;
    char buf[1024];
    for (;;) {
        const ssize_t n = recv(sock, buf, sizeof(buf), 0);
        if (n > 0) {
            resp.append(buf, static_cast<size_t>(n));
        } else {
            break;
        }
    }
    close(sock);
    out_bytes = resp.size();

    const bool is_200 = (resp.find("HTTP/1.1 200") == 0 || resp.find("HTTP/1.0 200") == 0);
    const bool has_choices = (resp.find("\"choices\"") != std::string::npos);
    if (!is_200 || !has_choices) {
        const std::string snippet = resp.substr(0, std::min<size_t>(resp.size(), 240));
        fprintf(stderr, "[qnx_http_client] HTTP error/invalid response (%zu bytes): %s\n",
                resp.size(), snippet.c_str());
        fflush(stderr);
        return false;
    }
    return true;
}

bool run_ipc_request(const std::string & dev_path, const std::string & prompt, size_t & out_bytes) {
    const int wfd = open(dev_path.c_str(), O_WRONLY);
    if (wfd < 0) {
        fprintf(stderr, "[qnx_http_client] open(%s, O_WRONLY) failed: %s\n",
                dev_path.c_str(), strerror(errno));
        return false;
    }
    const ssize_t wr = write(wfd, prompt.data(), prompt.size());
    close(wfd);
    if (wr < 0) {
        fprintf(stderr, "[qnx_http_client] write(%s) failed: %s\n",
                dev_path.c_str(), strerror(errno));
        fflush(stderr);
        return false;
    }

    const int rfd = open(dev_path.c_str(), O_RDONLY);
    if (rfd < 0) {
        fprintf(stderr, "[qnx_http_client] open(%s, O_RDONLY) failed: %s\n",
                dev_path.c_str(), strerror(errno));
        fflush(stderr);
        return false;
    }
    out_bytes = 0;
    char buf[512];
    for (;;) {
        const ssize_t n = read(rfd, buf, sizeof(buf));
        if (n > 0) {
            out_bytes += static_cast<size_t>(n);
        } else {
            break;
        }
    }
    close(rfd);
    return out_bytes > 0;
}

void print_usage(const char * prog) {
    fprintf(stderr,
            "Usage: %s --mode <http|ipc> [options]\n"
            "  --host <ip>         HTTP host (default: 127.0.0.1)\n"
            "  --port <port>       HTTP port (default: 8080)\n"
            "  --device <path>     IPC device path (default: /dev/llm/nemotron-json)\n"
            "  --count <n>         Number of sequential requests (default: 3)\n"
            "  --n-predict <n>     HTTP max_tokens cap (default: 16)\n"
            "  --interval-ms <ms>  Pause between requests in ms (default: 250)\n"
            "  --cpu <id>          Pin to specific CPU >=1 (default: 0 -> Cores 1-3, 0x0e)\n"
            "  --health            Probe GET /health and exit 0 on HTTP 200 OK\n",
            prog);
}

} // namespace

int main(int argc, char ** argv) {
    std::string mode = "http";
    std::string host = "127.0.0.1";
    int port = 8080;
    std::string device = "/dev/llm/nemotron-json";
    int count = 3;
    int n_predict = 16;
    int interval_ms = 250;
    int cpu_id = 0;
    bool health_only = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--mode" && i + 1 < argc) {
            mode = argv[++i];
        } else if (arg == "--host" && i + 1 < argc) {
            host = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            port = atoi(argv[++i]);
        } else if (arg == "--device" && i + 1 < argc) {
            device = argv[++i];
        } else if (arg == "--count" && i + 1 < argc) {
            count = atoi(argv[++i]);
        } else if (arg == "--n-predict" && i + 1 < argc) {
            n_predict = atoi(argv[++i]);
        } else if (arg == "--interval-ms" && i + 1 < argc) {
            interval_ms = atoi(argv[++i]);
        } else if (arg == "--cpu" && i + 1 < argc) {
            cpu_id = atoi(argv[++i]);
        } else if (arg == "--health") {
            health_only = true;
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

    if (health_only) {
        return check_http_health(host, port) ? 0 : 1;
    }

    const std::string prompt = "Dist=0.4m Spd=1.2m/s. JSON action:";
    std::vector<double> rtt_ms;
    rtt_ms.reserve(static_cast<size_t>(std::max(1, count)));

    for (int i = 0; i < count; ++i) {
        size_t bytes = 0;
        const double t0 = monotonic_ms();
        const bool ok = (mode == "http")
                            ? run_http_request(host, port, n_predict, bytes)
                            : run_ipc_request(device, prompt, bytes);
        const double dt = monotonic_ms() - t0;
        if (ok) {
            rtt_ms.push_back(dt);
            printf("[qnx_http_client] mode=%s req=%d/%d rtt_ms=%.2f bytes=%zu\n",
                   mode.c_str(), i + 1, count, dt, bytes);
            fflush(stdout);
        } else {
            fprintf(stderr, "[qnx_http_client] mode=%s req=%d/%d FAILED (%.2f ms)\n",
                    mode.c_str(), i + 1, count, dt);
            fflush(stderr);
        }
        if (i + 1 < count && interval_ms > 0) {
            usleep(static_cast<useconds_t>(interval_ms) * 1000U);
        }
    }

    if (rtt_ms.empty()) {
        return 1;
    }
    double sum = 0.0;
    for (double v : rtt_ms) {
        sum += v;
    }
    printf("=== qnx_http_client summary (mode=%s, ok=%zu/%d, avg_rtt_ms=%.2f) ===\n",
           mode.c_str(), rtt_ms.size(), count, sum / static_cast<double>(rtt_ms.size()));
    fflush(stdout);
    return 0;
}
