# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
"""Post the autofix patch as GitHub review suggestions.

A suggestion can only sit on lines that are part of the PR diff. Changes elsewhere stay in the
patch (artifact `DLS_ci-fixes`) and the review body says how to apply it. Earlier suggestions of the
bot are kept when unchanged and deleted when they are stale, so reruns do not pile up comments.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import sys
import tempfile
from dataclasses import dataclass, field

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import triage  # noqa: E402  pylint: disable=wrong-import-position,import-error

# pylint: disable=protected-access
KINDS = {
    "autofix": {
        "marker": "<!-- dls-autofix-suggestion -->",
        "title": "\U0001F6E0 Automatic fixes (code style / license headers)",
        "intro": "Automatic fix suggested by CI (code style or license header).",
        "patch": "autofix.patch",
    },
    "ai": {
        "marker": "<!-- dls-ai-fix-suggestion -->",
        "title": "\U0001F916 AI-proposed fixes (advisory)",
        "intro": "Fix proposed by an AI model. The failing check (pylint or shellcheck) passes with it, but review it "
                 "before applying.",
        "patch": "ai-fix.patch",
    },
}
MARKER = KINDS["autofix"]["marker"]
BOT_LOGIN = "github-actions[bot]"
MAX_SUGGESTIONS = 20
MAX_SUGGESTION_LINES = 100
MAX_LINE_LEN = 1000

_FILE_RE = re.compile(r"^\+\+\+ b/(?P<path>[^\t\r\n\"]+)")
_HUNK_RE = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@")


@dataclass
class Hunk:
    path: str
    old_start: int
    new_start: int
    new_count: int
    old: list = field(default_factory=list)
    new: list = field(default_factory=list)
    complete: bool = True


def parse_patch(text):
    """Hunks of a unified diff (git diff -U1); files with unusual names and deletions are skipped."""
    hunks, path, current = [], None, None
    for line in text.split("\n"):
        if line.startswith("diff --git "):
            path, current = None, None
            continue
        if current is None and line.startswith("+++ "):
            match = _FILE_RE.match(line)
            path = match["path"] if match else None
            continue
        match = _HUNK_RE.match(line)
        if match and path:
            current = Hunk(path, int(match[1]), int(match[3]), int(match[4]) if match[4] is not None else 1)
            hunks.append(current)
            continue
        if current is None:
            continue
        if line.startswith("\\"):
            current.complete = False
        elif line[:1] == " ":
            current.old.append(line[1:])
            current.new.append(line[1:])
        elif line[:1] == "-":
            current.old.append(line[1:])
        elif line[:1] == "+":
            current.new.append(line[1:])
    return hunks


def diff_ranges(files):
    """{path: [(first, last)]}: new-side line ranges of the hunks of the PR diff, the only lines that take comments."""
    out = {}
    for item in files:
        for line in (item.get("patch") or "").split("\n"):
            match = _HUNK_RE.match(line)
            if match:
                start = int(match[3])
                count = int(match[4]) if match[4] is not None else 1
                if count:
                    out.setdefault(item["filename"], []).append((start, start + count - 1))
    return out


def locate(hunk, ranges):
    """(first, last, new lines) of the smallest replacement inside the PR diff, or None."""
    old, new = hunk.old, hunk.new
    if not hunk.complete or any("\r" in line for line in old + new):
        return None
    if len(new) > MAX_SUGGESTION_LINES or any(len(line) > MAX_LINE_LEN for line in new):
        return None
    lead = 0
    while lead < min(len(old), len(new)) and old[lead] == new[lead]:
        lead += 1
    trail = 0
    while trail < min(len(old), len(new)) - lead and old[-1 - trail] == new[-1 - trail]:
        trail += 1
    for cut_lead in range(lead, -1, -1):
        for cut_trail in range(trail, -1, -1):
            old_part = old[cut_lead:len(old) - cut_trail]
            if not old_part:
                continue
            first = hunk.old_start + cut_lead
            last = first + len(old_part) - 1
            if any(a <= first and last <= b for a, b in ranges):
                return first, last, new[cut_lead:len(new) - cut_trail]
    return None


def build_comment(path, first, last, new_lines, kind="autofix"):
    longest = max((len(m) for line in new_lines for m in re.findall(r"`+", line)), default=0)
    ticks = "`" * max(3, longest + 1)
    body = "".join(f"{line}\n" for line in new_lines)
    text = f"{KINDS[kind]['intro']}\n\n{ticks}suggestion\n{body}{ticks}\n{KINDS[kind]['marker']}"
    comment = {"path": path, "line": last, "side": "RIGHT", "body": text}
    if first < last:
        comment.update(start_line=first, start_side="RIGHT")
    return comment


def comment_key(comment):
    return (comment["path"], comment.get("start_line") or comment["line"], comment["line"], comment["body"])


def plan(hunks, ranges, kind="autofix"):
    """(comments, number of changes that cannot be shown as suggestions)."""
    comments, rest = [], 0
    for hunk in hunks:
        found = locate(hunk, ranges.get(hunk.path, ())) if len(comments) < MAX_SUGGESTIONS else None
        if found:
            comments.append(build_comment(hunk.path, *found, kind=kind))
        else:
            rest += 1
    return comments, rest


def review_body(count, rest, kind="autofix"):
    info = KINDS[kind]
    paragraphs = [f"{info['marker']}\n### {info['title']}"]
    if count:
        paragraphs.append(f"{count} suggestion(s) below. To apply chosen ones in a single commit: open the "
                          "**Files changed** tab, click **Add suggestion to batch** on each of them, then "
                          "**Commit suggestions**.")
    if rest:
        paragraphs.append(f"{rest} more change(s) touch lines outside this PR's diff and cannot be shown as suggestions.")
    paragraphs.append("To apply all fixes from this review, download the `DLS_ci-fixes` artifact from the CI run summary, "
                      f"extract `{info['patch']}` into the repository root and run `git apply {info['patch']}`.")
    return "\n\n".join(paragraphs) + "\n"


def _stream(endpoint, jq):
    return triage._json_stream(triage._gh(["api", "--paginate", endpoint, "--jq", jq]))


def pr_files(repo, pr):
    return _stream(f"repos/{repo}/pulls/{pr}/files?per_page=100", ".[] | {filename, patch}")


def bot_comments(repo, pr, marker=MARKER):
    jq = (f'.[] | select(.user.login == "{BOT_LOGIN}") | select(.body | contains("{marker}")) '
          "| {id, path, line, start_line, body}")
    return _stream(f"repos/{repo}/pulls/{pr}/comments?per_page=100", jq)


def bot_review_bodies(repo, pr, marker=MARKER):
    jq = f'.[] | select(.user.login == "{BOT_LOGIN}") | select(.body | contains("{marker}")) | {{body}}'
    return [item["body"] for item in _stream(f"repos/{repo}/pulls/{pr}/reviews?per_page=100", jq)]


def _post_json(endpoint, payload):
    with tempfile.NamedTemporaryFile("w", suffix=".json", delete=False, encoding="utf-8") as handle:
        json.dump(payload, handle)
    try:
        triage._gh(["api", "--method", "POST", endpoint, "--input", handle.name])
    finally:
        os.unlink(handle.name)


def post_review(repo, pr, sha, body, comments):
    review = {"commit_id": sha, "event": "COMMENT", "body": body, "comments": comments}
    try:
        _post_json(f"repos/{repo}/pulls/{pr}/reviews", review)
        return
    except RuntimeError as exc:
        print(f"warning: review rejected ({exc}); posting the suggestions one by one", file=sys.stderr)
    for comment in comments:
        try:
            _post_json(f"repos/{repo}/pulls/{pr}/comments", {**comment, "commit_id": sha})
        except RuntimeError as exc:
            print(f"warning: suggestion for {comment['path']}:{comment['line']} rejected: {exc}", file=sys.stderr)


def run(repo, pr, sha, patch_text, kind="autofix"):
    marker = KINDS[kind]["marker"]
    hunks = parse_patch(patch_text)
    ranges = diff_ranges(pr_files(repo, pr)) if hunks else {}
    comments, rest = plan(hunks, ranges, kind)
    wanted = {comment_key(c) for c in comments}

    kept = set()
    deleted = 0
    for existing in bot_comments(repo, pr, marker):
        key = comment_key(existing)
        if existing.get("line") is not None and key in wanted:
            kept.add(key)
            continue
        try:
            triage._gh(["api", "--method", "DELETE", f"repos/{repo}/pulls/comments/{existing['id']}"])
            deleted += 1
        except RuntimeError as exc:
            print(f"warning: cannot delete a stale suggestion: {exc}", file=sys.stderr)

    fresh = [c for c in comments if comment_key(c) not in kept]
    print(f"suggest[{kind}]: {len(comments)} suggestion(s) wanted, {len(kept)} already posted, {deleted} stale deleted, "
          f"{len(fresh)} new, {rest} outside the PR diff")
    if not fresh and not rest:
        return
    body = review_body(len(fresh), rest, kind)
    if not fresh and body in bot_review_bodies(repo, pr, marker):
        return
    post_review(repo, pr, sha, body, fresh)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", required=True)
    parser.add_argument("--pr", required=True)
    parser.add_argument("--sha", required=True, help="head commit of the PR the patch was made against")
    parser.add_argument("--patch", required=True)
    parser.add_argument("--kind", choices=sorted(KINDS), default="autofix")
    args = parser.parse_args(argv)
    if not args.pr.isdigit():
        parser.error("--pr must be a number")
    if not re.fullmatch(r"[0-9a-f]{40}", args.sha):
        parser.error("--sha must be a full commit hash")

    try:
        with open(args.patch, encoding="utf-8") as handle:
            patch_text = handle.read()
    except OSError:
        patch_text = ""
    try:
        run(args.repo, args.pr, args.sha, patch_text, args.kind)
    except RuntimeError as exc:
        print(f"warning: automatic fix suggestions failed: {exc}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
