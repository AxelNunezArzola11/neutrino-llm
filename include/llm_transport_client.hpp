// Shared zero-dependency QNX 8.0 IPC (/dev/llm) and HTTP (io-sock) client helpers.
// Reused by benchmarks/qnx_http_vs_ipc/qnx_http_client.cpp and examples/neutrino_vision_hud.cpp.
#pragma once

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace neutrino_llm {

inline bool check_http_health(const std::string & host, int port, int timeout_sec = 2) {
    const int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        return false;
    }
    struct timeval tv{};
    tv.tv_sec = timeout_sec;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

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

inline std::string json_escape(const std::string & s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        if (c == '\\') {
            out += "\\\\";
        } else if (c == '"') {
            out += "\\\"";
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else {
            out.push_back(c);
        }
    }
    return out;
}

inline std::string extract_openai_content(const std::string & http_resp) {
    const size_t body_pos = http_resp.find("\r\n\r\n");
    const std::string body = (body_pos != std::string::npos) ? http_resp.substr(body_pos + 4) : http_resp;
    const std::string key = "\"content\":\"";
    size_t pos = body.find(key);
    if (pos == std::string::npos) {
        return body.substr(0, std::min<size_t>(body.size(), 160));
    }
    pos += key.size();
    std::string out;
    bool esc = false;
    for (size_t i = pos; i < body.size(); ++i) {
        char c = body[i];
        if (esc) {
            if (c == 'n') {
                out.push_back(' ');
            } else {
                out.push_back(c);
            }
            esc = false;
        } else if (c == '\\') {
            esc = true;
        } else if (c == '"') {
            break;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

inline bool run_http_chat_request(const std::string & host,
                                  int port,
                                  const std::string & prompt,
                                  int max_tokens,
                                  std::string & out_text,
                                  int timeout_sec = 90) {
    out_text.clear();
    const int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        return false;
    }
    struct timeval tv{};
    tv.tv_sec = timeout_sec;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1 ||
        connect(sock, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        close(sock);
        return false;
    }

    static const std::string kSysPrompt =
        "You are a QNX real-time robot safety controller. Reply ONLY with JSON matching "
        "{\"action\":\"STOP\"|\"SLOW\"|\"PROCEED\",\"speed\":0.0-1.0,\"reason\":\"short\"}";
    static const std::string kGbnfGrammar =
        "root   ::= \"{\" ws \"\\\"action\\\":\" ws action \",\" ws \"\\\"speed\\\":\" ws num \",\" ws \"\\\"reason\\\":\" ws str \"}\"\n"
        "action ::= \"\\\"STOP\\\"\" | \"\\\"SLOW\\\"\" | \"\\\"PROCEED\\\"\"\n"
        "num    ::= (\"0\" | [1-9][0-9]*) (\".\" [0-9]{1,2})?\n"
        "str    ::= \"\\\"\" [^\"\\\\\\n\\r]{3,24} \"\\\"\"\n"
        "ws     ::= [ ]?\n";

    const std::string body =
        "{\"model\":\"local\",\"messages\":["
        "{\"role\":\"system\",\"content\":\"" + json_escape(kSysPrompt) + "\"},"
        "{\"role\":\"user\",\"content\":\"" + json_escape(prompt) + "\"}"
        "],\"max_tokens\":" + std::to_string(max_tokens) +
        ",\"temperature\":0.0,\"grammar\":\"" + json_escape(kGbnfGrammar) + "\"}";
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

    const bool is_200 = (resp.find("HTTP/1.1 200") == 0 || resp.find("HTTP/1.0 200") == 0);
    if (!is_200 || resp.find("\"choices\"") == std::string::npos) {
        return false;
    }
    out_text = extract_openai_content(resp);
    return !out_text.empty();
}

// Native QNX /dev/llm IPC request with EBUSY retry handling.
inline bool run_ipc_llm_request(const std::string & dev_path,
                                const std::string & prompt,
                                std::string & out_text,
                                int max_ebusy_retries = 5) {
    out_text.clear();
    for (int attempt = 0; attempt <= max_ebusy_retries; ++attempt) {
        const int wfd = open(dev_path.c_str(), O_WRONLY);
        if (wfd < 0) {
            if (errno == EBUSY && attempt < max_ebusy_retries) {
                usleep(100000);
                continue;
            }
            return false;
        }
        const ssize_t wr = write(wfd, prompt.data(), prompt.size());
        const int wr_err = errno;
        close(wfd);
        if (wr < 0) {
            if (wr_err == EBUSY && attempt < max_ebusy_retries) {
                usleep(100000);
                continue;
            }
            return false;
        }

        const int rfd = open(dev_path.c_str(), O_RDONLY);
        if (rfd < 0) {
            return false;
        }
        char buf[512];
        for (;;) {
            const ssize_t n = read(rfd, buf, sizeof(buf));
            if (n > 0) {
                out_text.append(buf, static_cast<size_t>(n));
            } else {
                break;
            }
        }
        close(rfd);
        return !out_text.empty();
    }
    return false;
}

inline bool read_file_small(const std::string & path, std::string & out) {
    out.clear();
    const int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        return false;
    }
    char buf[1024];
    for (;;) {
        const ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            out.append(buf, static_cast<size_t>(n));
        } else {
            break;
        }
    }
    close(fd);
    return !out.empty();
}

} // namespace neutrino_llm
