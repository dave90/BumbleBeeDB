#!/usr/bin/env python3
# ===----------------------------------------------------------------------===
#
#                         BumbleBeeDB
#
# stored_report.py
#
# Identification: benchmarks/stored_report.py
#
# ===----------------------------------------------------------------------===
"""Print the stored-table TPC-H results as one markdown table.

Joins the newest result file of the three configs of that benchmark (best time of each query):
BumbleBeeDB on its own tables, SQLite on its own tables, and BumbleBeeDB on parquet files with the
same rows. Run the three configs first; see README.md.
"""
import csv
import sys
from math import prod
from pathlib import Path

RESULTS = Path(__file__).resolve().parent / "results"
STORED, SQLITE, PARQUET = "bumblebeedb_tpch_stored", "sqlite_tpch_stored", "bumblebeedb_tpch_parquet"
OPEN_TEST = "tpch_open"  # start-up cost, listed but not part of the averages


def load(config_name: str) -> dict[str, dict]:
    """Read the newest result file of ``config_name`` as ``{test: row}``."""
    files = sorted(RESULTS.glob(f"{config_name}_[0-9]*.csv"))
    if not files:
        sys.exit(f"no results for {config_name}: run configs/{config_name}.json first")
    with open(files[-1], newline="") as handle:
        return {row["test"]: row for row in csv.DictReader(handle)}


def failed(row: dict) -> bool:
    """A query that errored, timed out or returned the wrong rows has no meaningful time."""
    return bool(row["error_tail"]) or row["match"] == "mismatch"


def main() -> None:
    stored, sqlite, parquet = load(STORED), load(SQLITE), load(PARQUET)
    print("| Query | BumbleBeeDB stored (s) | SQLite stored (s) | vs SQLite "
          "| BumbleBeeDB parquet (s) | stored vs parquet |")
    print("|---|---:|---:|---:|---:|---:|")
    times, left_out = [], []
    for test in stored:
        if test not in sqlite or test not in parquet:
            left_out.append(f"{test} (not in all three results)")
            continue
        rows = (stored[test], sqlite[test], parquet[test])
        if any(failed(row) for row in rows):
            left_out.append(f"{test} (failed or wrong rows)")
            continue
        own, lite, files = (float(row["min"]) for row in rows)
        print(f"| {test.removeprefix('tpch_')} | {own:.3f} | {lite:.3f} | {own / lite:.2f}x "
              f"| {files:.3f} | {own / files:.2f}x |")
        if test != OPEN_TEST:
            times.append((own, lite, files))
    if times:
        def geomean(ratios: list[float]) -> float:
            return prod(ratios) ** (1 / len(ratios))

        own, lite, files = (sum(column) for column in zip(*times))
        print(f"| **Total, {len(times)} queries** | {own:.3f} | {lite:.3f} | {own / lite:.2f}x "
              f"| {files:.3f} | {own / files:.2f}x |")
        print(f"| **Geometric mean** | | | {geomean([t[0] / t[1] for t in times]):.2f}x "
              f"| | {geomean([t[0] / t[2] for t in times]):.2f}x |")
    if left_out:
        print("\nLeft out: " + ", ".join(left_out))


if __name__ == "__main__":
    main()
