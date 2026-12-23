#!/usr/bin/env python3
# ===----------------------------------------------------------------------===
#
#                         BumbleBeeDB
#
# dml_report.py
#
# Identification: benchmarks/dml_report.py
#
# ===----------------------------------------------------------------------===
"""Measure DML on BumbleBeeDB and SQLite, print the README's table and draw its chart.

Runs both DML configs PASSES times, alternating the engines so that both see the same machine
conditions, each pass on a fresh database. The time of a test is its best over all passes: these
statements take a few milliseconds, and one pass alone is mostly noise.

The chart goes to images/dml.svg. Keep the machine idle while this runs.
"""
import argparse
import csv
import re
import subprocess
import sys
from math import ceil, floor, log10, prod
from pathlib import Path

HERE = Path(__file__).resolve().parent
CHART = HERE / "images" / "dml.svg"
SQLITE, OWN = "sqlite_dml", "bumblebeedb_dml"

GREY, INK, GRID, AXIS = "#666666", "#191919", "#e7e7e7", "#9c9c9c"
SERIES = (("SQLite", "#257de0"), ("BumbleBeeDB", "#f47230"))
WIDTH, LEFT, RIGHT, TOP = 760, 110.0, 670.0, 88
ROW, BAR = 34, 11


def run_pass(config_name: str) -> dict[str, float]:
    """Run one config once; return the time in seconds of each test."""
    done = subprocess.run([sys.executable, "benchmark_runner.py", f"configs/{config_name}.json"], cwd=HERE,
                          capture_output=True, text=True, check=True)
    saved = re.search(r"^Saved -> (.+)$", done.stdout, re.MULTILINE)
    if saved is None or "[WARN]" in done.stdout:
        sys.exit(f"{config_name} failed:\n{done.stdout}{done.stderr}")
    with open(HERE / saved.group(1), newline="") as handle:
        rows = list(csv.DictReader(handle))
    failed = [row["test"] for row in rows if row["error_tail"]]
    if failed:
        sys.exit(f"{config_name}: failed tests: {', '.join(failed)}")
    return {row["test"].removeprefix("dml_"): float(row["min"]) for row in rows}


def draw(results: list[tuple[str, float, float]], subtitle: str) -> str:
    """Draw paired bars on a log axis that spans whole decades around the times."""
    times = [time for _, *pair in results for time in pair]
    low, high = floor(log10(min(times) * 0.9)), ceil(log10(max(times)))
    bottom = TOP + ROW * len(results) + 4

    def x_of(time: float) -> float:
        return LEFT + (log10(time) - low) / (high - low) * (RIGHT - LEFT)

    out = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{WIDTH}" height="{bottom + 64}" '
        f'viewBox="0 0 {WIDTH} {bottom + 64}" font-family="-apple-system,Segoe UI,Helvetica,Arial,sans-serif">',
        f'<rect width="{WIDTH}" height="{bottom + 64}" fill="#ffffff" rx="8"/>',
        f'<text x="20" y="30" font-size="17" font-weight="600" fill="{INK}">DML: BumbleBeeDB vs SQLite</text>',
        f'<text x="20" y="50" font-size="12" fill="{GREY}">{subtitle}</text>',
    ]
    for (name, color), left in zip(SERIES, (20, 110)):
        out.append(f'<rect x="{left}" y="64" width="12" height="12" fill="{color}" rx="2"/>'
                   f'<text x="{left + 18}" y="74" font-size="12" fill="{INK}">{name}</text>')
    ticks = [step * 10.0 ** decade for decade in range(low, high) for step in (1, 2, 5)] + [10.0 ** high]
    for tick in ticks:
        x = x_of(tick)
        out.append(f'<line x1="{x:.1f}" x2="{x:.1f}" y1="{TOP}" y2="{bottom}" stroke="{GRID}"/>')
        out.append(f'<text x="{x:.1f}" y="{bottom + 16}" font-size="11" fill="{GREY}" '
                   f'text-anchor="middle">{tick * 1000:g} ms</text>')
    out.append(f'<text x="{(LEFT + RIGHT) / 2}" y="{bottom + 34}" font-size="11" fill="{GREY}" '
               'text-anchor="middle">time (log scale)</text>')
    for index, (test, own, lite) in enumerate(results):
        y = TOP + ROW * index
        out.append(f'<text x="100" y="{y + 24}" font-size="12" fill="{INK}" text-anchor="end">{test}</text>')
        for (name, color), time, top in zip(SERIES, (lite, own), (y + 9, y + 9 + BAR + 2)):
            out.append(f'<path d="M{LEFT},{top} H{x_of(time) - 4:.1f} a4,4 0 0 1 4,4 v{BAR - 8} a4,4 0 0 1 -4,4 '
                       f'H{LEFT} Z" fill="{color}"><title>{test} {name}: {time * 1000:.1f} ms</title></path>')
        out.append(f'<text x="740" y="{y + 24}" font-size="12" fill="{INK}" text-anchor="end">{own / lite:.2f}x</text>')
    out.append(f'<line x1="{LEFT}" x2="{LEFT}" y1="{TOP}" y2="{bottom}" stroke="{AXIS}"/>')
    out.append(f'<text x="20" y="{bottom + 50}" font-size="11" fill="{GREY}">'
               'Shorter bars are better; ratio = BumbleBeeDB ÷ SQLite.</text>')
    out.append("</svg>")
    return "\n".join(out) + "\n"


def main() -> None:
    parser = argparse.ArgumentParser(description="DML benchmark: README table and chart")
    parser.add_argument("--passes", type=int, default=12)
    args = parser.parse_args()

    best: dict[str, dict[str, float]] = {SQLITE: {}, OWN: {}}
    for _ in range(args.passes):
        for config_name, times in best.items():
            for test, time in run_pass(config_name).items():
                times[test] = min(time, times.get(test, time))

    results = [(test, own, best[SQLITE][test]) for test, own in best[OWN].items()]
    geomean = prod(own / lite for _, own, lite in results) ** (1 / len(results))
    print("| Test | BumbleBeeDB (ms) | SQLite (ms) | Ratio |\n|---|---:|---:|---:|")
    for test, own, lite in results:
        print(f"| {test} | {own * 1000:.1f} | {lite * 1000:.1f} | {own / lite:.2f}x |")
    own, lite = (sum(column) for column in list(zip(*results))[1:])
    faster = sum(row[1] < row[2] for row in results)
    print(f"| **Total, {len(results)} tests** | {own * 1000:.1f} | {lite * 1000:.1f} | {own / lite:.2f}x |")
    print(f"| **Geometric mean** | | | {geomean:.2f}x |")
    print(f"\nBumbleBeeDB is faster in {faster} of {len(results)} tests.")

    subtitle = f"best wall time per test over {args.passes} passes · geomean {geomean:.2f}"
    CHART.write_text(draw(results, subtitle), encoding="utf-8")
    print(f"Chart: {CHART.relative_to(HERE)}")


if __name__ == "__main__":
    main()
