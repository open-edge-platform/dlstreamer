# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
"""Prepare automatic fixes for the files a pull request changes.

Fixes only what CI checks and a tool can do without judgement: the copyright year (or a missing
header) and clang-format. The checkout is edited in place and the result is written as a unified
patch; suggest.py turns that patch into review suggestions.
"""
from __future__ import annotations

import argparse
import datetime
import os
import re
import shutil
import subprocess
import sys

# Same definition of "current year" as the license header check (rules-checker.py).
YEAR = datetime.datetime.now().year
SKIPPED_PREFIXES = ("thirdparty/", ".github/skills/")
CLANG_FORMAT_EXTENSIONS = (".c", ".cc", ".cpp", ".h", ".hh", ".hpp")
HEADER_WINDOW = 2000

_BAR = "=" * 78
HEADERS = {
    "c": ("/*******************************************************************************\n"
          " * Copyright (C) {year} Intel Corporation\n"
          " *\n"
          " * SPDX-License-Identifier: MIT\n"
          " ******************************************************************************/\n"),
    "sharp": (f"# {_BAR}\n# Copyright (C) {{year}} Intel Corporation\n#\n# SPDX-License-Identifier: MIT\n# {_BAR}\n"),
    "rem": (f"@REM {_BAR}\n@REM Copyright (C) {{year}} Intel Corporation\n@REM\n"
            f"@REM SPDX-License-Identifier: MIT\n@REM {_BAR}\n"),
}
_YEARS_RE = re.compile(r"Copyright \(C\) (\d{4})(?:-(\d{4}))? Intel Corporation")


def header_style(path):
    name = os.path.basename(path)
    if name.endswith(("CMakeLists.txt", ".py", ".sh")):
        return "sharp"
    if name.endswith((".c", ".cpp", ".h", ".hpp")):
        return "c"
    if name.endswith(".bat"):
        return "rem"
    return None


def add_header(text, style):
    newline = "\r\n" if "\r\n" in text else "\n"
    header = HEADERS[style].format(year=YEAR).replace("\n", newline)
    prefix = ""
    if text.startswith("#!"):
        end = text.find("\n")
        end = len(text) if end < 0 else end + 1
        prefix, text = text[:end], text[end:]
        if not prefix.endswith("\n"):
            prefix += newline
    separator = "" if not text or text.startswith(("\n", "\r\n")) else newline
    return prefix + header + separator + text


def fixed_license(path, text):
    """File content with a current copyright year or a new header; None when there is nothing to fix."""
    style = header_style(path)
    if style is None or not text.strip():
        return None
    head = text[:HEADER_WINDOW]
    match = _YEARS_RE.search(head)
    if match:
        if int(match[2] or match[1]) >= YEAR:
            return None
        end = match.end(2) if match[2] else match.end(1)
        return text[:match.start(1)] + f"{match[1]}-{YEAR}" + text[end:]
    if re.search("copyright", head, re.IGNORECASE):
        return None
    return add_header(text, style)


def changed_files(repo, base):
    proc = subprocess.run(["git", "-C", repo, "diff", "--name-only", "-z", "--diff-filter=AM", f"{base}...HEAD"],
                          capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        raise RuntimeError(proc.stderr.strip()[:300])
    return [p for p in proc.stdout.split("\0") if p and not p.startswith(SKIPPED_PREFIXES)]


def fix_licenses(repo, files):
    fixed = 0
    for rel in files:
        path = os.path.join(repo, rel)
        try:
            with open(path, encoding="utf-8", newline="") as handle:
                text = handle.read()
        except (OSError, UnicodeDecodeError):
            continue
        new = fixed_license(rel, text)
        if new is not None and new != text:
            with open(path, "w", encoding="utf-8", newline="") as handle:
                handle.write(new)
            fixed += 1
    return fixed


def run_clang_format(repo, files):
    binary = shutil.which("clang-format")
    sources = [f for f in files if f.endswith(CLANG_FORMAT_EXTENSIONS)]
    if not binary:
        if sources:
            print("autofix: clang-format is not installed, skipping formatting", file=sys.stderr)
        return
    for rel in sources:
        subprocess.run([binary, "-i", rel], cwd=repo, capture_output=True, check=False, timeout=120)


def write_patch(repo, out):
    proc = subprocess.run(["git", "-C", repo, "diff", "-U1", "--no-color", "--no-ext-diff"],
                          capture_output=True, check=False)
    patch = proc.stdout.decode("utf-8", "replace")
    # A non-empty file keeps the artifact upload (and the later download) working when there is nothing to fix.
    with open(out, "w", encoding="utf-8", newline="") as handle:
        handle.write(patch or "\n")
    return patch.count("\ndiff --git ") + patch.startswith("diff --git ")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo-dir", default=".")
    parser.add_argument("--base", required=True, help="ref the PR is compared with, e.g. origin/main")
    parser.add_argument("--out", default="autofix.patch")
    args = parser.parse_args(argv)

    try:
        files = changed_files(args.repo_dir, args.base)
    except RuntimeError as exc:
        print(f"warning: cannot list the changed files: {exc}", file=sys.stderr)
        return 0
    licenses = fix_licenses(args.repo_dir, files)
    run_clang_format(args.repo_dir, files)
    changed = write_patch(args.repo_dir, args.out)
    print(f"autofix: {len(files)} changed file(s), {licenses} license fix(es), {changed} file(s) in the patch")
    return 0


if __name__ == "__main__":
    sys.exit(main())
