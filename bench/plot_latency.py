#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Turn the CSV of bench/run-latency.sh into Markdown tables and an SVG chart.

Usage: bench/plot_latency.py bench/results/<build id>/latency.csv [--svg FILE]

Prints the run conditions and three tables on stdout (round trip by payload size, C stubs
against C++ wrappers, 1 kHz caller under load) and writes latency-size.svg next to the CSV (or --svg FILE): median
and p99.9 round-trip time against payload size, one line pair per transport, both axes
logarithmic. Standard library only.
"""

from __future__ import annotations

import argparse
import csv
import math
import sys
from pathlib import Path

COLOURS = {"qnx": "#1f77b4", "uds": "#c0392b"}
SCENARIOS = {
    "jit-quiet": "idle CPU",
    "jit-hog": "priority-15 hog",
    "jit-flood": "flood clients",
    "jit-flood-hog": "flood clients and hog",
}


def fmt(ns: float) -> str:
    us = float(ns) / 1000.0
    if us >= 1000.0:
        return f"{us / 1000.0:.1f} ms"
    return f"{us:.1f} µs"


def size_name(size: int) -> str:
    return f"{size} B" if size < 1024 else f"{size // 1024} KiB"


def load(path: Path) -> tuple[list[str], list[dict[str, str]]]:
    lines = path.read_text().splitlines()
    notes = [line[2:] for line in lines if line.startswith("# ")]
    rows = list(csv.DictReader(line for line in lines if not line.startswith("#")))
    return notes, rows


def rtt_table(rows: list[dict[str, str]]) -> str:
    out = [
        "| Transport | Payload | Calls | Median | p99 | p99.9 | Max | Calls per second | CPU per call |",
        "|-----------|---------|-------|--------|-----|-------|-----|------------------|--------------|",
    ]
    for r in rows:
        out.append(
            f"| {r['transport']} | {size_name(int(r['size_bytes']))} | {r['calls']} | "
            f"{fmt(r['p50_ns'])} | {fmt(r['p99_ns'])} | {fmt(r['p999_ns'])} | {fmt(r['max_ns'])} | "
            f"{int(r['calls_per_s']):,} | {fmt(r['cpu_ns_per_call'])} |"
        )
    return "\n".join(out)


def wrapper_table(rows: list[dict[str, str]]) -> str:
    out = [
        "| Transport | Client and server | Calls | Median | p99 | p99.9 | CPU per call |",
        "|-----------|-------------------|-------|--------|-----|-------|--------------|",
    ]
    for r in rows:
        side = "C++ wrappers" if r["label"].endswith("-cpp") else "C stubs"
        out.append(
            f"| {r['transport']} | {side} | {r['calls']} | {fmt(r['p50_ns'])} | "
            f"{fmt(r['p99_ns'])} | {fmt(r['p999_ns'])} | {fmt(r['cpu_ns_per_call'])} |"
        )
    return "\n".join(out)


def jitter_table(rows: list[dict[str, str]]) -> str:
    out = [
        "| Transport | Load | Calls | Median | p99 | p99.9 | Max | Std. deviation | Calls over 1 ms |",
        "|-----------|------|-------|--------|-----|-------|-----|----------------|-----------------|",
    ]
    for r in rows:
        scenario = next(
            (t for key, t in SCENARIOS.items() if r["label"].endswith(key)), r["label"]
        )
        transport = r["transport"] + (
            " without inheritance" if r["fixed_priority"] == "1" else ""
        )
        out.append(
            f"| {transport} | {scenario} | {r['calls']} | {fmt(r['p50_ns'])} | {fmt(r['p99_ns'])} | "
            f"{fmt(r['p999_ns'])} | {fmt(r['max_ns'])} | {fmt(r['stddev_ns'])} | {r['over_1ms']} |"
        )
    return "\n".join(out)


def svg(rows: list[dict[str, str]], subtitle: str) -> str:
    width, height, left, right, top, bottom = 760, 420, 80, 150, 70, 50
    sizes = sorted({int(r["size_bytes"]) for r in rows})
    lo_x, hi_x = math.log10(sizes[0]), math.log10(sizes[-1])
    lo_y, hi_y = 3.0, 6.0  # 1 µs .. 1 ms

    def x(size: int) -> float:
        span = (hi_x - lo_x) or 1.0
        return left + (math.log10(size) - lo_x) / span * (width - left - right)

    def y(ns: float) -> float:
        v = min(max(math.log10(max(ns, 1.0)), lo_y), hi_y)
        return height - bottom - (v - lo_y) / (hi_y - lo_y) * (height - top - bottom)

    out = [
        (
            f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width} {height}" '
            'font-family="sans-serif" font-size="13">'
        ),
        f'<rect width="{width}" height="{height}" fill="#ffffff"/>',
        (
            '<text x="20" y="28" font-size="17" font-weight="bold" fill="#1a1a1a">'
            "Round-trip time of one echo call by payload size</text>"
        ),
        f'<text x="20" y="48" fill="#555555">{subtitle}</text>',
    ]
    for exp, text in ((3, "1 µs"), (4, "10 µs"), (5, "100 µs"), (6, "1 ms")):
        gy = y(10.0**exp)
        out.append(
            f'<line x1="{left}" y1="{gy:.1f}" x2="{width - right}" y2="{gy:.1f}" stroke="#dddddd"/>'
        )
        out.append(
            f'<text x="{left - 8}" y="{gy + 4:.1f}" text-anchor="end" fill="#555555">{text}</text>'
        )
    for size in sizes:
        out.append(
            f'<text x="{x(size):.1f}" y="{height - bottom + 20}" text-anchor="middle" '
            f'fill="#555555">{size_name(size)}</text>'
        )
    for transport in sorted({r["transport"] for r in rows}):
        colour = COLOURS.get(transport, "#555555")
        mine = sorted(
            (r for r in rows if r["transport"] == transport),
            key=lambda r: int(r["size_bytes"]),
        )
        for key, dash, name in (
            ("p50_ns", "", "median"),
            ("p999_ns", ' stroke-dasharray="5 4"', "p99.9"),
        ):
            pts = " ".join(
                f"{x(int(r['size_bytes'])):.1f},{y(float(r[key])):.1f}" for r in mine
            )
            out.append(
                f'<polyline points="{pts}" fill="none" stroke="{colour}" stroke-width="2"{dash}/>'
            )
            last = mine[-1]
            out.append(
                f'<text x="{x(int(last["size_bytes"])) + 8:.1f}" y="{y(float(last[key])) + 4:.1f}" '
                f'fill="{colour}">{transport} {name}</text>'
            )
        for r in mine:
            out.append(
                f'<circle cx="{x(int(r["size_bytes"])):.1f}" cy="{y(float(r["p50_ns"])):.1f}" r="3.5" '
                f'fill="{colour}"/>'
            )
    out.append("</svg>")
    return "\n".join(out) + "\n"


def main() -> int:
    parser = argparse.ArgumentParser(description=(__doc__ or "").splitlines()[0])
    parser.add_argument("csv", type=Path)
    parser.add_argument("--svg", type=Path, default=None)
    args = parser.parse_args()
    notes, rows = load(args.csv)
    if not rows:
        print(f"plot: no rows in {args.csv}", file=sys.stderr)
        return 1
    cmp = [r for r in rows if r["label"].endswith(("-c", "-cpp"))]
    rtt = [r for r in rows if "-rtt-" in r["label"] and r not in cmp]
    jit = [r for r in rows if "-jit-" in r["label"]]
    print("\n".join(f"- {n}" for n in notes))
    if rtt:
        print("\n" + rtt_table(rtt))
    if cmp:
        print("\n" + wrapper_table(cmp))
    if jit:
        print("\n" + jitter_table(jit))
    if rtt:
        target = (
            args.svg if args.svg is not None else args.csv.with_name("latency-size.svg")
        )
        first = rtt[0]
        target.write_text(
            svg(
                rtt,
                f"qmp {first['version']} · {first['calls']} calls per point · one CPU",
            )
        )
        print(f"\nchart: {target}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
