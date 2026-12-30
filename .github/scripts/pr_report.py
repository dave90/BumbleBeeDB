#!/usr/bin/env python3
# ===----------------------------------------------------------------------===
#
#                         BumbleBeeDB
#
# pr_report.py
#
# Identification: .github/scripts/pr_report.py
#
# ===----------------------------------------------------------------------===
"""What the pull request jobs of ci.yml read from and write to the pull request.

    pr_report.py context    collect what the reviewer reads, into .review/
    pr_report.py review     post the reviewer's assessment and findings; fail if one is blocking
    pr_report.py result     post the state of the whole run; fail unless everything is fine

Claude only returns data (REVIEW_JSON). Whether a pull request is blocked is decided here, by fixed
rules, and an answer that is missing or broken counts as a failure, never as a pass.

Environment: GH_TOKEN, REPO (owner/name), PR (number), HEAD_SHA, BASE_REF, RUN_URL; for `review` also
REVIEW_JSON; for `result` also NEEDS (the `needs` context as JSON), REPORT (a file) and FORK.
"""
import json
import os
import re
import subprocess
import sys
from pathlib import Path

RESULT_MARK = "<!-- bumblebeedb-ci-result -->"
BOT = "github-actions[bot]"
# Anyone can comment on a public repository. Only these authors' words reach the reviewer.
TRUSTED = {"OWNER", "MEMBER", "COLLABORATOR"}
MAX_BODY = 60000  # GitHub refuses a comment of more than 65536 characters


def env(name: str) -> str:
    return os.environ[name]


def api(path: str, payload: dict | None = None, method: str = "GET"):
    """Call the GitHub API; with a payload, send it as JSON."""
    command = ["gh", "api", "--method", method, f"repos/{env('REPO')}/{path}"]
    if payload is not None:
        command += ["--input", "-"]
    done = subprocess.run(command, input=json.dumps(payload) if payload is not None else None,
                          capture_output=True, text=True)
    if done.returncode != 0:
        sys.exit(f"GitHub refused {method} {path}: {done.stdout}{done.stderr}")
    return json.loads(done.stdout) if done.stdout.strip() else None


def api_list(path: str) -> list[dict]:
    items, page = [], 1
    while True:
        batch = api(f"{path}?per_page=100&page={page}")
        items += batch
        if len(batch) < 100:
            return items
        page += 1


def diff() -> str:
    """The change as GitHub shows it: against the commit the branch started from."""
    return subprocess.run(["git", "diff", "--no-color", "--no-ext-diff", f"origin/{env('BASE_REF')}...{env('HEAD_SHA')}"],
                          check=True, capture_output=True, encoding="utf-8", errors="replace").stdout


def shown_lines(patch: str) -> dict[str, set[int]]:
    """The lines of each new file that the diff shows: GitHub takes inline comments only there."""
    lines: dict[str, set[int]] = {}
    current: set[int] = set()
    left_old = left_new = number = 0
    for line in patch.split("\n"):
        if left_old > 0 or left_new > 0:
            if line.startswith("+"):
                current.add(number)
                number, left_new = number + 1, left_new - 1
            elif line.startswith("-"):
                left_old -= 1
            elif not line.startswith("\\"):
                current.add(number)
                number, left_old, left_new = number + 1, left_old - 1, left_new - 1
        elif line.startswith("+++ "):
            current = lines.setdefault(line[4:].strip().strip('"').removeprefix("b/"), set())
        elif hunk := re.match(r"@@ -\d+(?:,(\d+))? \+(\d+)(?:,(\d+))? @@", line):
            left_old, number, left_new = int(hunk[1] or 1), int(hunk[2]), int(hunk[3] or 1)
    return lines


def write_context() -> int:
    folder = Path(".review")
    folder.mkdir(exist_ok=True)
    pull = api(f"pulls/{env('PR')}")
    (folder / "pull_request.md").write_text(f"# {pull['title']}\n\n{pull['body'] or '(no description)'}\n")
    (folder / "diff.patch").write_text(diff())
    comments = []
    for path in (f"issues/{env('PR')}/comments", f"pulls/{env('PR')}/reviews", f"pulls/{env('PR')}/comments"):
        for item in api_list(path):
            trusted = item.get("author_association") in TRUSTED or item["user"]["login"] == BOT
            if trusted and item.get("body") and RESULT_MARK not in item["body"]:
                place = f", on {item['path']}:{item.get('line') or 'an older version'}" if "path" in item else ""
                when = item.get("created_at") or item.get("submitted_at")
                comments.append((when, f"## {item['user']['login']}, {when}{place}\n\n{item['body']}\n"))
    (folder / "earlier_comments.md").write_text("\n".join(text for _, text in sorted(comments)) or "(none)\n")
    return 0


def post_review() -> int:
    try:
        review = json.loads(env("REVIEW_JSON"))
        assessment = review["assessment"].strip()
        findings = [{**finding, "blocking": finding["severity"] != "minor"} for finding in review["findings"]]
        findings = [(f["blocking"], f["title"], f["body"], f.get("path") or "", f.get("line") or 0) for f in findings]
    except (ValueError, KeyError, TypeError, AttributeError) as error:
        print(f"::error::The reviewer returned no usable review ({type(error).__name__}: {error}). Run this job again.")
        return 1

    findings.sort(key=lambda finding: not finding[0])
    blocking = sum(finding[0] for finding in findings)
    verdict = (f"❌ **Final assessment: {blocking} blocking finding{'s' * (blocking > 1)}**" if blocking
               else "✅ **Final assessment: nothing blocking**")
    body = [f"## Independent review by Claude\n\n{verdict}\n\n{assessment}\n\n### Findings\n"]
    if not findings:
        body.append("None.")
    shown, inline = shown_lines(diff()), []
    for number, (is_blocking, title, text, path, line) in enumerate(findings, 1):
        label = "🔴 Blocking" if is_blocking else "🟡 Minor"
        place = f" (`{path}{f':{line}' if line else ''}`)" if path else ""
        body.append(f"**{number}. {label}: {title}**{place}\n\n{text}\n")
        if line in shown.get(path, ()):
            inline.append({"path": path, "line": line, "side": "RIGHT", "body": f"**{label}: {title}**\n\n{text}"})
    body.append(f"\n---\n_Commit {env('HEAD_SHA')[:10]}, [run]({env('RUN_URL')}). Written by Claude Code._")
    api(f"pulls/{env('PR')}/reviews", {"commit_id": env("HEAD_SHA"), "event": "COMMENT",
                                       "body": "\n".join(body)[:MAX_BODY], "comments": inline}, "POST")
    print(f"Posted the review: {len(findings)} findings, {blocking} blocking")
    if blocking:
        print(f"::error::The review has {blocking} blocking findings. See the review on the pull request.")
    return 1 if blocking else 0


def post_result() -> int:
    needs = {name: job["result"] for name, job in json.loads(env("NEEDS")).items()}
    fork = env("FORK") == "true"
    review, benchmark = needs.pop("review"), needs.pop("benchmark")
    broken = sorted(name for name, result in needs.items() if result != "success")

    def row(name: str, good: bool, text: str) -> str:
        return f"| {'✅' if good else '❌'} | {name} | {text} |"

    review_text = {"success": "Nothing blocking", "failure": "Blocking findings, or the review could not run",
                   "skipped": "Not run: a pull request from a fork gets no token. Review it by hand"}
    benchmark_text = {"success": "No regression", "failure": "A regression, or the benchmarks could not run",
                      "skipped": "Not run: they wait for a clean review and passing tests"}
    good = review == "success" and benchmark == "success" and not broken
    report = Path(env("REPORT"))
    body = [RESULT_MARK, f"## {'✅ Ready to merge' if good else '❌ Not ready to merge'}", "",
            "| | Check | Result |", "|---|---|---|",
            row("Review", review == "success", review_text.get(review, review)),
            row("Tests", not broken, f"Failed: {', '.join(broken)}" if broken else "All passed"),
            row("Benchmarks", benchmark == "success", benchmark_text.get(benchmark, benchmark)), ""]
    if report.exists():
        body += ["### Benchmarks", "", report.read_text()]
    body.append(f"\n---\n_Commit {env('HEAD_SHA')[:10]}, [run]({env('RUN_URL')})._")
    text = "\n".join(body)[:MAX_BODY]
    if summary := os.environ.get("GITHUB_STEP_SUMMARY"):
        Path(summary).write_text(text)
    if not fork:  # a fork's run may not write to the pull request
        old = [item["id"] for item in api_list(f"issues/{env('PR')}/comments")
               if item["user"]["login"] == BOT and RESULT_MARK in item["body"]]
        if old:
            api(f"issues/comments/{old[0]}", {"body": text}, "PATCH")
        else:
            api(f"issues/{env('PR')}/comments", {"body": text}, "POST")
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit({"context": write_context, "review": post_review, "result": post_result}[sys.argv[1]]())
