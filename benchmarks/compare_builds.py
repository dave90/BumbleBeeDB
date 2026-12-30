#!/usr/bin/env python3
# ===----------------------------------------------------------------------===
#
#                         BumbleBeeDB
#
# compare_builds.py
#
# Identification: benchmarks/compare_builds.py
#
# ===----------------------------------------------------------------------===
"""Run the benchmarks on two builds of BumbleBeeDB and tell whether the second one is slower.

CI runs this on every pull request (.github/workflows/pr-gate.yml), with the
build of the target branch as ``--base`` and the build of the pull request as ``--head``.

The builds take turns on the same machine, and the time of a test is its best over all rounds. A
shared machine is noisy, so a test that looks slow is measured again, on its own data: it counts as
a regression only if the second measurement, which ignores the first one, says so too.

Exits with 1 on a regression or if a test fails only on ``--head``. A different *result* is only
reported: a pull request may fix a wrong one, and some queries have ties that any order satisfies.

Each build gets its own copy of the harness, and so its own databases: they are not required to
read each other's files. Run prepare_data.py first; suites whose data is missing are skipped.
"""
import argparse
import csv
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from math import exp, log
from pathlib import Path
from statistics import mean, median

HERE = Path(__file__).resolve().parent
BUILDS = ("base", "head")


@dataclass(frozen=True)
class Suite:
    title: str
    config: str        # name of the file in configs/, without .json
    prefix: str        # only the tests whose name starts with this
    needs: str         # the generated setup script must mention this, or the data is not there
    rounds: int
    keep_db: bool      # load the database once, not in every round
    sequence: bool     # the tests depend on each other: always run all of them


SUITES = {
    "clickbench": Suite("ClickBench", "bumblebeedb_olap", "clickbench_", " hits ", 4, True, False),
    "tpch": Suite("TPC-H on parquet", "bumblebeedb_tpch_parquet", "tpch_", " lineitem ", 6, True, False),
    "stored": Suite("TPC-H on stored tables", "bumblebeedb_tpch_stored", "tpch_", " lineitem ", 4, True, False),
    "dml": Suite("DML", "bumblebeedb_dml", "dml_", " bench ", 12, False, True),
}


@dataclass
class Times:
    """The times of one test: one per round and build, in seconds."""
    base: list[float] = field(default_factory=list)
    head: list[float] = field(default_factory=list)

    def ratio(self) -> float:
        return min(self.head) / min(self.base)

    def slower(self, limit: float, min_diff: float) -> bool:
        """The best time is over the limit, and the typical round agrees that the build is slower."""
        paired = median(head / base for base, head in zip(self.base, self.head))
        return (self.ratio() > 1 + limit and min(self.head) - min(self.base) > min_diff
                and paired > 1 + limit / 2)


@dataclass
class Result:
    times: dict[str, Times] = field(default_factory=dict)
    failed: dict[str, dict[str, str]] = field(default_factory=lambda: {build: {} for build in BUILDS})
    different: set[str] = field(default_factory=set)

    def compared(self) -> dict[str, Times]:
        """The tests that ran on both builds."""
        broken = self.failed["base"].keys() | self.failed["head"].keys()
        return {name: times for name, times in self.times.items()
                if times.base and times.head and name not in broken}

    def mean_ratio(self) -> float:
        ratios = [times.ratio() for times in self.compared().values()]
        return exp(mean(log(ratio) for ratio in ratios)) if ratios else 1.0


def own_folder(harness: Path, location: str) -> Path:
    """A folder of this build with links to the parquet files in ``location``."""
    folder = harness / "external" / location.strip("/").replace("/", "_")
    folder.mkdir(parents=True, exist_ok=True)
    for file in Path(location).glob("*.parquet"):
        link = folder / file.name
        if not link.exists():
            link.symlink_to(file.resolve())
    return folder


def make_harness(work: Path, build: str) -> Path:
    """Copy the harness for one build, with its own databases and its own external tables.

    The first build that opens a folder of parquet files writes a manifest into it, and the other one
    would read that. So each build gets its own folders, with links to the same big files.
    """
    harness = work / build
    shutil.copytree(HERE, harness, ignore=lambda folder, _: {"data", "results"} if Path(folder) == HERE else set())
    for part in ("setup", "dml"):
        shutil.copytree(HERE / "data" / part, harness / "data" / part)
    for script in (harness / "data" / "setup").glob("bumblebeedb_*.sql"):
        script.write_text(re.sub(r"location='([^']+)'", lambda match: f"location='{own_folder(harness, match[1])}'",
                                 script.read_text()))
    # The base saves its query results as the reference, and the head compares its own with them.
    (work / "expected").mkdir(exist_ok=True)
    (harness / "results").mkdir()
    (harness / "results" / "_expected").symlink_to(work / "expected")
    for suite in SUITES.values():
        path = harness / "configs" / f"{suite.config}.json"
        config = json.loads(path.read_text())
        config["comparison_config"] = f"configs/{suite.config}.json" if build == "head" else None
        path.write_text(json.dumps(config))
    return harness


def run_round(harness: Path, binary: Path, suite: Suite, tests: list[str], skip_setup: bool) -> list[dict]:
    """Run the tests once on one build; return the rows of the CSV the runner saves."""
    command = [sys.executable, "benchmark_runner.py", f"configs/{suite.config}.json", "--only", ",".join(tests)]
    if skip_setup:
        command.append("--skip-setup")
    done = subprocess.run(command, cwd=harness, env={**os.environ, "BBDB_BIN": str(binary)},
                          capture_output=True, text=True)
    saved = re.search(r"^Saved -> (.+)$", done.stdout, re.MULTILINE)
    if done.returncode != 0 or saved is None or "[WARN]" in done.stdout:
        raise RuntimeError(f"{suite.title} could not run on the {harness.name} build:\n"
                           f"{done.stdout[-3000:]}{done.stderr[-3000:]}")
    with open(harness / saved.group(1), newline="") as handle:
        return list(csv.DictReader(handle))


def measure(suite: Suite, tests: list[str], harness: dict[str, Path], binary: dict[str, Path], loaded: bool) -> Result:
    result = Result()
    # Where the base saves its query results. A test whose result changes from one round of the base to
    # the next has ties without a fixed order: comparing the head with it says nothing.
    saved = harness["base"] / "results" / "_expected" / suite.config
    first_output: dict[str, str] = {}
    unstable = set()
    for number in range(suite.rounds):
        # Swap who goes first, so that neither build always finds the warmer machine.
        for build in BUILDS if number % 2 == 0 else BUILDS[::-1]:
            skip_setup = suite.keep_db and (loaded or number > 0)
            for row in run_round(harness[build], binary[build], suite, tests, skip_setup):
                name = row["test"]
                if row["error_tail"]:
                    result.failed[build][name] = row["error_tail"]
                    continue
                getattr(result.times.setdefault(name, Times()), build).append(float(row["min"]))
                if build == "head" and row["match"] == "mismatch":
                    result.different.add(name)
            if build == "base" and saved.exists():
                for file in saved.glob("*.out"):
                    if first_output.setdefault(file.stem, file.read_text()) != file.read_text():
                        unstable.add(file.stem)
        print(f"  {suite.title}: round {number + 1} of {suite.rounds}", flush=True)
    result.different -= unstable
    return result


def slow_tests(result: Result, args: argparse.Namespace) -> set[str]:
    return {name for name, times in result.compared().items() if times.slower(args.limit, args.min_diff_ms / 1000)}


def percent(ratio: float) -> str:
    return f"{(ratio - 1) * 100:+.1f}%"


def run_suite(suite: Suite, harness: dict[str, Path], binary: dict[str, Path],
              args: argparse.Namespace) -> tuple[list[str], list[str]]:
    """Measure one suite. Returns its problems and its part of the report, both as Markdown lines."""
    config = json.loads((harness["base"] / "configs" / f"{suite.config}.json").read_text())
    tests = [test["test"] for test in config["tests"] if test["test"].startswith(suite.prefix)]
    result = measure(suite, tests, harness, binary, loaded=False)
    problems, notes = [], []

    suspects = slow_tests(result, args)
    suite_slow = result.mean_ratio() > 1 + args.suite_limit
    confirmed = set()
    if suspects or suite_slow:
        print(f"  {suite.title}: measuring again: {'the whole suite' if suite_slow else ', '.join(sorted(suspects))}",
              flush=True)
        again = measure(suite, tests if suite_slow or suite.sequence else sorted(suspects), harness, binary, loaded=True)
        confirmed = suspects & slow_tests(again, args)
        for name in sorted(confirmed):
            problems.append(f"{suite.title} `{name}` is {percent(result.times[name].ratio()).lstrip('+')} slower "
                            f"({percent(again.times[name].ratio())} when measured again).")
        if suite_slow and again.mean_ratio() > 1 + args.suite_limit:
            problems.append(f"{suite.title} is {percent(result.mean_ratio()).lstrip('+')} slower on average "
                            f"({percent(again.mean_ratio())} when measured again).")
        for build in BUILDS:
            result.failed[build] |= again.failed[build]
        result.different |= again.different

    for name, error in sorted(result.failed["head"].items()):
        # The message is the engine's own text: keep it from being read as Markdown.
        text = error.replace("`", "'")
        if name in result.failed["base"]:
            notes.append(f"`{name}` fails on both builds.")
        else:
            problems.append(f"{suite.title} `{name}` fails: `{text}`")
    if result.different:
        notes.append("Different results on the two builds (expected where ties have no fixed order, or if this change "
                     "fixes a wrong result): " + ", ".join(f"`{name}`" for name in sorted(result.different)) + ".")

    compared = result.compared()
    total = {build: sum(min(getattr(times, build)) for times in compared.values()) for build in BUILDS}
    report = [f"| {suite.title}, {len(compared)} tests | {total['base']:.2f} s | {total['head']:.2f} s "
              f"| {percent(result.mean_ratio())} |"]
    details = ["", f"<details><summary>{suite.title}: the time of each test</summary>", "",
               "| Test | Base (ms) | This PR (ms) | Change | |", "|---|---:|---:|---:|---|"]
    for name, times in compared.items():
        mark = "**slower**" if name in confirmed else "not confirmed" if name in suspects else ""
        details.append(f"| {name} | {min(times.base) * 1000:.1f} | {min(times.head) * 1000:.1f} "
                       f"| {percent(times.ratio())} | {mark} |")
    details += ["", *[f"* {note}" for note in notes], "", "</details>"]
    return problems, report + details


def main() -> int:
    parser = argparse.ArgumentParser(description="Compare the benchmarks of two builds of BumbleBeeDB")
    parser.add_argument("--base", required=True, type=Path, help="the shell of the build to compare with")
    parser.add_argument("--head", required=True, type=Path, help="the shell of the build under test")
    parser.add_argument("--suites", default=",".join(SUITES), help=f"any of {', '.join(SUITES)} (default: all)")
    parser.add_argument("--limit", type=float, default=0.10, help="how much slower one test may be (default 0.10)")
    parser.add_argument("--suite-limit", type=float, default=0.05,
                        help="how much slower the mean of a suite may be (default 0.05)")
    parser.add_argument("--min-diff-ms", type=float, default=2.0,
                        help="ignore a test that is slower by less than this (default 2)")
    parser.add_argument("--report", type=Path, help="write the report, as Markdown, to this file too")
    args = parser.parse_args()

    names = [name for name in args.suites.split(",") if name]
    if unknown := set(names) - set(SUITES):
        parser.error(f"unknown suites: {', '.join(sorted(unknown))}")
    binary = {build: getattr(args, build).resolve() for build in BUILDS}
    for path in binary.values():
        if not os.access(path, os.X_OK):
            parser.error(f"{path} is not a program")

    problems, rows, details, skipped = [], [], [], []
    with tempfile.TemporaryDirectory(prefix="bbdb_compare_") as folder:
        harness = {build: make_harness(Path(folder), build) for build in BUILDS}
        for suite in (SUITES[name] for name in names):
            script = HERE / "data" / "setup" / f"{suite.config}.sql"
            if not script.exists() or suite.needs not in script.read_text():
                skipped.append(suite.title)
                continue
            found, (row, *more) = run_suite(suite, harness, binary, args)
            problems += found
            rows.append(row)
            details += more

    if not rows:
        problems.append("No benchmark ran: no suite has its data.")
    lines = ["**Problems found.**" if problems else "**No regression.**", ""]
    lines += [f"* {problem}" for problem in problems]
    if skipped:
        lines.append(f"* Skipped, because the data is missing: {', '.join(skipped)}.")
    lines += ["", "| Benchmark | Base | This PR | Mean change |", "|---|---:|---:|---:|", *rows, "",
              f"Best time of each test. A test fails the check when it is over {args.limit:.0%} and "
              f"{args.min_diff_ms:g} ms slower, a suite when its mean is over {args.suite_limit:.0%} slower, "
              "each in two separate measurements.", *details]
    text = "\n".join(lines) + "\n"
    print("\n" + text)
    if args.report:
        args.report.write_text(text)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
