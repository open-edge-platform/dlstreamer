# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
"""Prepare automatic fixes for the files a pull request changes.

Fixes only what CI checks and a tool can do without judgement: the copyright year (or a missing
header), clang-format and the yamllint comment spacing on lines the PR added. The checkout is edited
in place and the result is written as a unified patch; suggest.py turns that patch into review
suggestions.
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
YAML_EXTENSIONS = (".yaml", ".yml")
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
_BLOCK_START_RE = re.compile(r"[:-]\s+[|>][+-]?\d*$")
_LINE_PREFIX_RE = re.compile(r"^\s*(?:-\s+)*")
_NEW_SIDE_RE = re.compile(r"^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@", re.MULTILINE)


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
                          capture_output=True, check=False)
    if proc.returncode != 0:
        raise RuntimeError(proc.stderr.decode("utf-8", "replace").strip()[:300])
    return [p for p in proc.stdout.decode("utf-8", "replace").split("\0") if p and not p.startswith(SKIPPED_PREFIXES)]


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


def comment_start(line):
    """Index of the '#' that starts a comment in a YAML line, or -1."""
    quote, i = None, 0
    while i < len(line):
        char = line[i]
        if quote == '"':
            if char == "\\":
                i += 1
            elif char == '"':
                quote = None
        elif quote == "'":
            if char == "'":
                if line[i + 1:i + 2] == "'":
                    i += 1
                else:
                    quote = None
        elif char in "\"'" and (i == 0 or line[i - 1] in " \t[{,"):
            quote = char
        elif char == "#" and (i == 0 or line[i - 1] in " \t"):
            return i
        i += 1
    return -1


def fixed_comment(line):
    """yamllint 'comments' rule: two spaces before an inline comment and a space after the '#'."""
    start = comment_start(line)
    if start < 0:
        return line
    before, comment = line[:start], line[start:]
    if before.strip() and not before.endswith("  "):
        before = before.rstrip(" \t") + "  "
    return before + re.sub(r"^#(?=[A-Za-z0-9])", "# ", comment)


def fixed_yaml_comments(text, only_lines=None):
    """YAML text with fixed comments (block scalars untouched), or None; only_lines limits the 1-based lines."""
    lines, block_indent, changed = text.split("\n"), None, False
    for number, line in enumerate(lines, 1):
        indent = len(line) - len(line.lstrip(" "))
        if block_indent is not None:
            if not line.strip() or indent > block_indent:
                continue
            block_indent = None
        if only_lines is None or number in only_lines:
            new = fixed_comment(line)
            if new != line:
                lines[number - 1] = new
                changed = True
        start = comment_start(line)
        content = (line if start < 0 else line[:start]).rstrip()
        if _BLOCK_START_RE.search(content):
            prefix = _LINE_PREFIX_RE.match(line).end()
            block_indent = indent if line[prefix:].startswith(("|", ">")) else prefix
    return "\n".join(lines) if changed else None


def added_lines(repo, base, rel):
    """1-based numbers of the lines the PR added or changed in a file."""
    proc = subprocess.run(["git", "-C", repo, "diff", "-U0", "--no-color", f"{base}...HEAD", "--", rel],
                          capture_output=True, check=False)
    lines = set()
    for match in _NEW_SIDE_RE.finditer(proc.stdout.decode("utf-8", "replace")):
        count = int(match[2]) if match[2] is not None else 1
        lines.update(range(int(match[1]), int(match[1]) + count))
    return lines


def fix_yaml_comments(repo, base, files):
    fixed = 0
    for rel in files:
        if not rel.endswith(YAML_EXTENSIONS):
            continue
        path = os.path.join(repo, rel)
        try:
            with open(path, encoding="utf-8", newline="") as handle:
                text = handle.read()
        except (OSError, UnicodeDecodeError):
            continue
        new = fixed_yaml_comments(text, added_lines(repo, base, rel))
        if new is not None:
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
    yaml_files = fix_yaml_comments(args.repo_dir, args.base, files)
    run_clang_format(args.repo_dir, files)
    changed = write_patch(args.repo_dir, args.out)
    print(f"autofix: {len(files)} changed file(s), {licenses} license fix(es), {yaml_files} yaml file(s) fixed, "
          f"{changed} file(s) in the patch")
    return 0


if __name__ == "__main__":
    sys.exit(main())
