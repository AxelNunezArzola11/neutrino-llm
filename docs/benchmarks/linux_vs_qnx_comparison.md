# QNX 8.0 vs. Linux Real-Time Jitter Comparison (Raspberry Pi 4B)

Target deadline: `max < 50.0 us` at `1 kHz` (`SCHED_FIFO prio=50`).

| Configuration | Samples | `>50 us` | `min` | `p50` | `p99` | `p99.9` | `max` | Verdict |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| QNX 8.0 + `/dev/llm` Native IPC (Core 0 vs Cores 1–3) | 30000 | 3 | 0.00 us | 0.69 us | 15.76 us | 37.19 us | **57.39 us** | **FAIL** |
| QNX 8.0 + `llama-server` HTTP (`io-sock` 127.0.0.1:8080) | 30000 | 537 | 0.00 us | 8.13 us | 56.04 us | 80.52 us | **141.20 us** | **FAIL** |
