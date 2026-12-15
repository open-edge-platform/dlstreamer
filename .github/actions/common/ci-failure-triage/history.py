# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
"""How often did each job and functional test fail in the last runs of the workflow on the base branch?

The summary lets the triage say "also failing on main" (or "not failing on main") instead of guessing
whether a PR caused a failure.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import sys
import tempfile
import urllib.parse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import triage  # noqa: E402  pylint: disable=wrong-import-position,import-error

# pylint: disable=protected-access
DEFAULT_RUNS = 5
LISTED_RUNS = 20
# Only platform jobs produce the functional test results artifacts.
_PLATFORM_JOB_RE = re.compile(r"\] Build and [Tt]est")


def list_runs(repo, workflow, branch, exclude_run, limit):
    """Newest completed push runs (success or failure) of the workflow on the branch."""
    jq = '.workflow_runs[] | select(.conclusion == "success" or .conclusion == "failure") | {id, head_sha}'
    query = f"branch={urllib.parse.quote(branch, safe='')}&event=push&status=completed&per_page={LISTED_RUNS}"
    out = triage._gh(["api", f"repos/{repo}/actions/workflows/{workflow}/runs?{query}", "--jq", jq])
    runs = [r for r in triage._json_stream(out) if str(r["id"]) != str(exclude_run)]
    return runs[:limit]


def failed_jobs(repo, run_id):
    jq = '.jobs[] | select(.conclusion == "failure" or .conclusion == "timed_out") | {name}'
    out = triage._gh(["api", "--paginate", f"repos/{repo}/actions/runs/{run_id}/jobs?per_page=100", "--jq", jq])
    return sorted({item["name"] for item in triage._json_stream(out)})


def failed_tests(repo, run_id):
    """(failed tests as 'test|label_mode', names of flaky tests) of a run, from its results artifacts."""
    with tempfile.TemporaryDirectory() as directory:
        try:
            triage._gh(["run", "download", str(run_id), "--repo", repo, "--pattern", "DLS_functional_tests_*_results",
                        "--dir", directory])
        except RuntimeError:
            return [], []
        functional = triage.collect_functional(directory)
    tests = sorted({f"{f.test}|{f.label}_{f.mode}" for f in functional.failures})
    return tests, sorted({item.split(" (")[0] for item in functional.flaky})


def collect(repo, workflow, branch, exclude_run, limit):
    def one(run):
        jobs = failed_jobs(repo, run["id"])
        tests, flaky = failed_tests(repo, run["id"]) if any(_PLATFORM_JOB_RE.search(j) for j in jobs) else ([], [])
        return {"id": run["id"], "sha": run["head_sha"], "failed_jobs": jobs, "failed_tests": tests, "flaky": flaky}

    listed = list_runs(repo, workflow, branch, exclude_run, limit)
    with ThreadPoolExecutor(max_workers=max(1, len(listed))) as pool:
        return {"branch": branch, "runs": list(pool.map(one, listed))}


def summarize(history):
    """Counts over the runs (newest first) in the shape triage.apply_history expects."""
    runs = history.get("runs") or []
    newest = runs[0] if runs else {}
    return {
        "branch": history.get("branch", ""),
        "runs": len(runs),
        "jobs": dict(Counter(name for r in runs for name in set(r["failed_jobs"]))),
        "tests": dict(Counter(key for r in runs for key in set(r["failed_tests"]))),
        "flaky": dict(Counter(name for r in runs for name in set(r["flaky"]))),
        "latest_failed_jobs": newest.get("failed_jobs", []),
        "latest_failed_tests": newest.get("failed_tests", []),
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", required=True)
    parser.add_argument("--workflow", default="dls-pr-workflow.yaml")
    parser.add_argument("--branch", default="main")
    parser.add_argument("--exclude-run", default="")
    parser.add_argument("--limit", type=int, default=DEFAULT_RUNS)
    parser.add_argument("--out", required=True)
    args = parser.parse_args(argv)

    try:
        summary = summarize(collect(args.repo, args.workflow, args.branch, args.exclude_run, args.limit))
    except (RuntimeError, KeyError) as exc:
        print(f"warning: no base-branch history: {exc}", file=sys.stderr)
        return 0
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "w", encoding="utf-8") as handle:
        json.dump(summary, handle, indent=2)
    print(f"history: {summary['runs']} run(s) of {args.workflow} on {args.branch}, "
          f"{len(summary['jobs'])} job(s) and {len(summary['tests'])} test(s) failed at least once")
    return 0


if __name__ == "__main__":
    sys.exit(main())
