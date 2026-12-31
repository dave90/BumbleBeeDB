#!/usr/bin/env python3
# ===----------------------------------------------------------------------===
#
#                         BumbleBeeDB
#
# pr_gate.py
#
# Identification: .github/scripts/pr_gate.py
#
# ===----------------------------------------------------------------------===
"""The steps of the pull request gate (.github/workflows/pr-gate.yml) that read or write GitHub.

    pr_gate.py started             replace the result of the last push with "Checking"
    pr_gate.py security-context    collect what the security reviewer reads, into .review/
    pr_gate.py security            post its assessment and findings; fail if there is any finding
    pr_gate.py context             collect what the reviewer reads, into .review/
    pr_gate.py review              post its assessment and findings; fail if one is blocking
    pr_gate.py tests               wait for the CI workflow; fail unless it passed
    pr_gate.py result              post the state of the whole run; fail unless everything is fine

Claude only returns data. Whether a pull request is blocked is decided here, by fixed rules, and an
answer that is missing or broken counts as a failure, never as a pass.

The workflow runs this file from main, never from the pull request, in a clone of main with full
history (all but `tests` and `result` need it). Nothing here may run code of the pull request.

Environment: GH_TOKEN, REPO (owner/name), PR (number), HEAD_SHA, RUN_URL; for `security`
and `review` also REVIEW_JSON; for `result` also NEEDS (the `needs` context as JSON), REPORT (a file) and FORK.
"""
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

# The rules that later pull requests are judged by. A change to them always needs the owner.
PROTECTED = (".github/", "benchmarks/")
NOT_PROTECTED = ("benchmarks/README.md", "benchmarks/images/")  # published results, not rules
BASE = "origin/main"
RESULT_MARK = "<!-- bumblebeedb-pr-gate -->"
BOT = "github-actions[bot]"
SECURITY_TITLE = "## Security review by Claude"
# What access tokens of Claude and GitHub start with. Reviews are public.
SECRET = re.compile(r"sk-ant-|gh[a-z]_\w{8}|github_pat_")
MAX_BODY = 60000  # GitHub refuses a comment of more than 65536 characters
MAX_FILES = 3000  # GitHub lists no more files of a pull request than this
TESTS_WORKFLOW = "ci.yml"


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


def api_list(path: str, key: str | None = None) -> list[dict]:
    """All pages of a list; ``key`` names the list inside each answer, if the answer is an object."""
    items, page = [], 1
    while True:
        batch = api(f"{path}{'&' if '?' in path else '?'}per_page=100&page={page}")
        batch = batch[key] if key else batch
        items += batch
        if len(batch) < 100:
            return items
        page += 1


def git(*args: str) -> str:
    return subprocess.run(["git", *args], check=True, stdout=subprocess.PIPE, encoding="utf-8",
                          errors="replace").stdout


def diff() -> str:
    """The change as GitHub shows it: against the commit the branch started from."""
    git("fetch", "--quiet", "origin", f"refs/pull/{env('PR')}/head")
    return git("diff", "--no-color", "--no-ext-diff", f"{BASE}...{env('HEAD_SHA')}")


def commits() -> str:
    """The change of every single commit, without its message: what a later commit removes stays public.

    Of a merge it shows what the merge itself changed (remerge), which is nothing for a clean one.
    """
    return git("log", "--reverse", "--patch", "--diff-merges=remerge", "--no-color", "--no-ext-diff",
               "--format=commit %H", f"{BASE}..{env('HEAD_SHA')}")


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


def check_out_code(folder: Path) -> None:
    """Put the pull request's files into ``folder``, as text to read and nothing else.

    Claude Code follows the CLAUDE.md, AGENTS.md and .claude/ of every folder it reads, so those of the
    pull request get other names. A symbolic link could lead the reviewer to files outside.
    """
    git("worktree", "add", "--quiet", "--force", "--detach", str(folder), env("HEAD_SHA"))
    for path in [path for path in folder.rglob("*") if path.is_symlink()]:
        path.unlink()
    for path in list(folder.rglob("*")):
        if path.name.lower() in ("claude.md", "claude.local.md", "agents.md"):
            path.rename(path.with_name(path.name + ".txt"))
    for path in [path for path in folder.rglob("*") if path.name.lower() == ".claude"]:
        shutil.move(path, path.with_name("claude-settings"))


def write_context(security: bool = False) -> int:
    """Collect what a reviewer reads: the code, and the earlier reviews.

    The author cannot talk to the reviewer. The title, the description, the commit messages and the
    comments of people are left out, because all of them could try to steer it. The security reviewer
    gets only its own reviews: the other reviewer reads web pages, which could have steered what it wrote.
    It also gets every commit, to find secrets that a later commit removed.
    """
    folder = Path(".review")
    folder.mkdir(exist_ok=True)
    (folder / "diff.patch").write_text(diff())
    if security:
        (folder / "commits.patch").write_text(commits())
    check_out_code(folder / "code")
    reviews = [f"## Review of {item['submitted_at']}, commit {item['commit_id'][:10]}\n\n{item['body']}\n"
               for item in api_list(f"pulls/{env('PR')}/reviews") if item["user"]["login"] == BOT and item["body"]
               and (not security or item["body"].startswith(SECURITY_TITLE))]
    (folder / "earlier_reviews.md").write_text("\n".join(reviews) or "(none)\n")
    return 0


def parse_review(text: str) -> tuple[str, list[tuple]]:
    """The reviewer's answer: its assessment and its findings, the blocking ones first.

    Raises ValueError if the answer is not a complete review.
    """
    if SECRET.search(text):
        raise ValueError("The review holds something that looks like an access token, so it is not posted")
    try:
        review = json.loads(text)
        findings = [(finding["severity"] != "minor", finding["title"], finding["body"],
                     (finding.get("path") or "").removeprefix(".review/code/"), finding.get("line") or 0)
                    for finding in review["findings"]]
        return review["assessment"].strip(), sorted(findings, key=lambda finding: not finding[0])
    except (ValueError, KeyError, TypeError, AttributeError) as error:
        raise ValueError(f"The reviewer returned no usable review ({type(error).__name__}: {error})") from error


def label(blocking: bool) -> str:
    return "🔴 Blocking" if blocking else "🟡 Minor"


def list_findings(findings: list[tuple]) -> list[str]:
    lines = []
    for number, (blocking, title, text, path, line) in enumerate(findings, 1):
        place = f" (`{path}{f':{line}' if line else ''}`)" if path else ""
        lines.append(f"**{number}. {label(blocking)}: {title}**{place}\n\n{text}\n")
    return lines or ["No findings.\n"]


def post_comment(text: str) -> bool:
    """Post the one comment that shows the state of the pull request, or replace it.

    A newer push has its own run. Returns False, and posts nothing, if there is one.
    """
    if api(f"pulls/{env('PR')}")["head"]["sha"] != env("HEAD_SHA"):
        return False
    text = f"{RESULT_MARK}\n{text}\n\n---\n_Commit {env('HEAD_SHA')[:10]}, [run]({env('RUN_URL')})._"
    old = [item["id"] for item in api_list(f"issues/{env('PR')}/comments")
           if item["user"]["login"] == BOT and RESULT_MARK in item["body"]]
    if old:
        api(f"issues/comments/{old[0]}", {"body": text}, "PATCH")
    else:
        api(f"issues/{env('PR')}/comments", {"body": text}, "POST")
    return True


def post_started() -> int:
    """Without this, "Ready to merge" of the last push would stay until the tests of this one are done."""
    post_comment("## ⏳ Checking\n\nThe reviews, the tests and the benchmarks of this commit are not done yet.")
    return 0


def post_failed(what: str) -> None:
    """Say that a review failed without waiting for the tests. `post_result` replaces this at the end."""
    post_comment(f"## ❌ Not ready to merge\n\n{what} The tests may still be running.")


def post_review(security: bool = False) -> int:
    """Post a review. In the security review every finding blocks, whatever severity it has."""
    name = "security review" if security else "review"
    try:
        assessment, findings = parse_review(env("REVIEW_JSON"))
    except ValueError as error:
        print(f"::error::{error}. Run this job again.")
        post_failed(f"The {name} could not be completed.")
        return 1

    if security:
        findings = [(True, *finding[1:]) for finding in findings]
    blocking = sum(finding[0] for finding in findings)
    if security:
        title = SECURITY_TITLE
        verdict = (f"❌ **{blocking} security problem{'s' * (blocking > 1)} found: the review stops here**" if blocking
                   else "✅ **All good: no security problem found, the review goes on**")
    else:
        title = "## Independent review by Claude"
        verdict = (f"❌ **Final assessment: {blocking} blocking finding{'s' * (blocking > 1)}**" if blocking
                   else "✅ **Final assessment: nothing blocking**")
    body = [f"{title}\n\n{verdict}\n\n{assessment}\n\n### Findings\n", *list_findings(findings),
            f"\n---\n_Commit {env('HEAD_SHA')[:10]}, [run]({env('RUN_URL')}). Written by Claude Code._"]
    shown = shown_lines(diff())
    inline = [{"path": path, "line": line, "side": "RIGHT", "body": f"**{label(is_blocking)}: {title}**\n\n{text}"}
              for is_blocking, title, text, path, line in findings if line in shown.get(path, ())]
    api(f"pulls/{env('PR')}/reviews", {"commit_id": env("HEAD_SHA"), "event": "COMMENT",
                                       "body": "\n".join(body)[:MAX_BODY], "comments": inline}, "POST")
    print(f"Posted the review: {len(findings)} findings, {blocking} blocking")
    if blocking:
        print(f"::error::The review has {blocking} blocking findings. See the review on the pull request.")
        post_failed(f"The {name} found {blocking} problem{'s' * (blocking > 1)} that must be solved first.")
    return 1 if blocking else 0


def wait_for_tests() -> int:
    """Take over the result of the CI workflow for this commit. The job's time limit ends the wait."""
    path = f"actions/workflows/{TESTS_WORKFLOW}/runs?event=pull_request&head_sha={env('HEAD_SHA')}"
    idle = 0
    while True:
        runs = api_list(path, "workflow_runs")
        if passed := [run for run in runs if run["conclusion"] == "success"]:
            print(f"The tests passed: {passed[0]['html_url']}")
            return 0
        # A run that a newer one replaced is cancelled, and the newer one may not be listed yet.
        idle = 0 if any(run["status"] != "completed" for run in runs) else idle + 1
        if idle >= 5:
            urls = ", ".join(f"{run['conclusion']}: {run['html_url']}" for run in runs) or "it never started"
            print(f"::error::The CI workflow did not pass ({urls}).")
            return 1
        time.sleep(60)


def protected_files() -> list[str]:
    files = api_list(f"pulls/{env('PR')}/files")
    if len(files) >= MAX_FILES:
        return ["(too many files to check)"]
    names = {file[key] for file in files for key in ("filename", "previous_filename") if key in file}
    return sorted(name for name in names if name.startswith(PROTECTED) and not name.startswith(NOT_PROTECTED))


def post_result() -> int:
    needs = json.loads(env("NEEDS"))
    security, review, tests, benchmark, second = (needs[job]["result"] for job in (
        "security", "review", "tests", "benchmark", "benchmark-review"))
    measured = needs["benchmark"]["outputs"].get("measured") == "true"
    rows, details = [], []

    def check(name: str, good: bool, text: str) -> None:
        rows.append((good, f"| {'✅' if good else '❌'} | {name} | {text} |"))

    if env("FORK") == "true":
        check("Origin", False, "**Needs the owner**: nothing runs for a pull request from a fork")
    check("Security review", security == "success", {
        "success": "No problem found",
        "failure": "Problems found, or the review could not run"}.get(security, security))
    check("Review", review == "success", {
        "success": "Nothing blocking", "failure": "Blocking findings, or the review could not run",
        "skipped": "Not run: it waits for a clean security review"}.get(review, review))
    check("Tests", tests == "success", {"success": "All passed", "failure": "Failed"}.get(tests, tests))
    check("Benchmarks", benchmark == "success", {
        "success": "No regression" if measured else "Not needed: the engine did not change",
        "failure": "A regression, or the benchmarks could not run",
        "skipped": "Not run: they wait for a clean review and passing tests"}.get(benchmark, benchmark))
    if measured:
        try:
            if second != "success":
                raise ValueError(f"The review of the benchmarks did not finish ({second})")
            assessment, findings = parse_review(needs["benchmark-review"]["outputs"].get("review", ""))
            blocking = any(finding[0] for finding in findings)
            check("Review of the benchmarks", not blocking, "Blocking findings" if blocking else "Nothing blocking")
            details += ["### The reviewer on the benchmarks", "", assessment, "", *list_findings(findings)]
        except ValueError as error:
            check("Review of the benchmarks", False, str(error).replace("\n", " ").replace("|", "/"))
    if changed := protected_files():
        check("Rules", False, "**Needs the owner**: this changes the rules for pull requests: "
              + ", ".join(f"`{name}`" for name in changed[:10]) + (" and more" if len(changed) > 10 else ""))

    good = all(ok for ok, _ in rows)
    report = Path(env("REPORT"))
    if report.is_file() and not report.is_symlink():
        details += ["### Benchmarks", "", report.read_text()]
    text = "\n".join([f"## {'✅ Ready to merge' if good else '❌ Not ready to merge'}", "",
                      "| | Check | Result |", "|---|---|---|", *(line for _, line in rows), "", *details])[:MAX_BODY]
    if summary := os.environ.get("GITHUB_STEP_SUMMARY"):
        Path(summary).write_text(text)
    if not post_comment(text):
        print("::error::This is not the latest commit of the pull request any more.")
        return 1
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit({"started": post_started, "security-context": lambda: write_context(security=True),
              "security": lambda: post_review(security=True), "context": write_context, "review": post_review,
              "tests": wait_for_tests, "result": post_result}[sys.argv[1]]())
