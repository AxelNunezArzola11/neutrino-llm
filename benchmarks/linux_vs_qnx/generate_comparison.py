#!/usr/bin/env python3
"""Parse QNX rt_watchdog and Linux linux_rt_watchdog CSVs to generate a
publication-ready Markdown comparison table (docs/benchmarks/linux_vs_qnx_comparison.md).
"""

import argparse
import csv
import math
from pathlib import Path
from typing import Dict, List, Optional


def load_jitter_csv(path: Path) -> List[float]:
    values: List[float] = []
    with path.open("r", encoding="utf-8") as fp:
        reader = csv.DictReader(fp)
        for row in reader:
            values.append(float(row["jitter_us"]))
    return values


def percentile(sorted_vals: List[float], p: float) -> float:
    if not sorted_vals:
        return 0.0
    idx = (p / 100.0) * (len(sorted_vals) - 1)
    lo = int(math.floor(idx))
    hi = min(lo + 1, len(sorted_vals) - 1)
    frac = idx - lo
    return sorted_vals[lo] * (1.0 - frac) + sorted_vals[hi] * frac


def summarize(label: str, path: Path, threshold_us: float) -> Dict[str, object]:
    vals = sorted(load_jitter_csv(path))
    over = sum(1 for v in vals if v > threshold_us)
    max_v = vals[-1] if vals else 0.0
    return {
        "label": label,
        "samples": len(vals),
        "over": over,
        "min": vals[0] if vals else 0.0,
        "p50": percentile(vals, 50.0),
        "p99": percentile(vals, 99.0),
        "p999": percentile(vals, 99.9),
        "max": max_v,
        "status": "PASS" if max_v < threshold_us else "FAIL",
    }


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate QNX vs Linux jitter comparison table.")
    parser.add_argument("--qnx", type=Path, required=True, help="QNX /dev/llm IPC rt_watchdog CSV path")
    parser.add_argument("--qnx-http", type=Path, default=None, help="QNX llama-server HTTP (io-sock) rt_watchdog CSV path")
    parser.add_argument("--linux-idle", type=Path, default=None, help="Linux idle CSV path")
    parser.add_argument("--linux-ollama", type=Path, default=None, help="Linux + Ollama HTTP CSV path")
    parser.add_argument("--linux-llamacpp", type=Path, default=None, help="Linux + llama.cpp pinned CSV path")
    parser.add_argument("--threshold-us", type=float, default=50.0, help="Pass/fail threshold in us")
    parser.add_argument(
        "--out",
        type=Path,
        default=Path("docs/benchmarks/linux_vs_qnx_comparison.md"),
        help="Output Markdown file path",
    )
    args = parser.parse_args()

    rows: List[Dict[str, object]] = []
    rows.append(summarize("QNX 8.0 + `/dev/llm` Native IPC (Core 0 vs Cores 1–3)", args.qnx, args.threshold_us))
    if args.qnx_http and args.qnx_http.is_file():
        rows.append(summarize("QNX 8.0 + `llama-server` HTTP (`io-sock` 127.0.0.1:8080)", args.qnx_http, args.threshold_us))
    if args.linux_idle and args.linux_idle.is_file():
        rows.append(summarize("Linux RPi OS Idle (Core 0 `SCHED_FIFO`)", args.linux_idle, args.threshold_us))
    if args.linux_llamacpp and args.linux_llamacpp.is_file():
        rows.append(summarize("Linux RPi OS + `llama.cpp` (Pinned Cores 1–3)", args.linux_llamacpp, args.threshold_us))
    if args.linux_ollama and args.linux_ollama.is_file():
        rows.append(summarize("Linux RPi OS + Ollama HTTP REST", args.linux_ollama, args.threshold_us))

    lines = [
        "# QNX 8.0 vs. Linux Real-Time Jitter Comparison (Raspberry Pi 4B)",
        "",
        f"Target deadline: `max < {args.threshold_us:.1f} us` at `1 kHz` (`SCHED_FIFO prio=50`).",
        "",
        "| Configuration | Samples | `>50 us` | `min` | `p50` | `p99` | `p99.9` | `max` | Verdict |",
        "| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |",
    ]
    for r in rows:
        lines.append(
            f"| {r['label']} | {r['samples']} | {r['over']} | "
            f"{r['min']:.2f} us | {r['p50']:.2f} us | {r['p99']:.2f} us | "
            f"{r['p999']:.2f} us | **{r['max']:.2f} us** | **{r['status']}** |"
        )
    lines.append("")

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text("\n".join(lines), encoding="utf-8")
    print(f"Wrote comparison table to {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
