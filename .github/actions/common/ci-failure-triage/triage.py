# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
"""Build a short Markdown triage report of the failed jobs of a GitHub Actions run.

Deterministic extraction only (no LLM): job logs and test reports are reduced to the
root-cause lines, a category, a hint where to look next and, for functional tests, a
verdict on how big the difference to the groundtruth (GT) is. Output: triage.md (full
report for the run summary), comment.md (short PR comment) and triage.json.
"""
from __future__ import annotations

import argparse
import glob
import html
import json
import os
import re
import subprocess
import sys
import xml.etree.ElementTree as ET
from dataclasses import asdict, dataclass, field
from datetime import datetime, timedelta

MARKER = "<!-- dls-ci-failure-triage -->"
AI_SLOT_START = "<!--ai-slot-->"
AI_SLOT_END = "<!--/ai-slot-->"
BOT_LOGIN = "github-actions[bot]"

FAILED_CONCLUSIONS = ("failure", "timed_out")
DERIVED_JOB_RE = re.compile(r"(?:^|/ )Check .+ Status$")
SELF_JOB_RE = re.compile(r"(?:^|/ )(?:CI failure triage|DLS AUTOFIX: .+)$")

MAX_EVIDENCE_LINES = 12
MAX_LINE_LEN = 300
MAX_FINDINGS_PER_JOB = 6
MAX_TABLE_ROWS = 30
MAX_COMMENT_JOBS = 10
MAX_GLANCE_EVIDENCE = 110

# GT verdict thresholds
# The comparator already fails a test at IoU <= 0.9 or confidence delta >= 0.08, so these sit above that.
COSMETIC_MIN_IOU = 0.80
COSMETIC_MAX_CONF_DELTA = 0.15
BORDERLINE_MIN_IOU = 0.70
# Rare unmatched boxes are typically low-confidence ones, which the comparator tolerates.
COSMETIC_MAX_BAD_FRAME_RATIO = 0.01
BORDERLINE_MAX_BAD_FRAME_RATIO = 0.05

KIND_ORDER = {"build": 0, "test": 1, "scan": 2, "infra": 3, "other": 4}
# Findings that only say "a build step failed"; the real cause is in other findings.
WRAPPER_TITLES = ("Docker build step failed", "Build tool reported failure")
# Usually follow from a repository outage rather than being a wrong package name.
CONSEQUENCE_TITLES = ("Package not found in the distro repository",)
GENERIC_TITLE = "No known failure pattern recognised"

CAUSE_CODE = "Problem in the change or its tests"
CAUSE_INFRA = "Likely infrastructure / flaky - rerun the job"
CAUSE_VALUES = "Check against expected values - see next step"
CAUSE_UNKNOWN = "Unknown - see log"
# cause -> (icon, short label for the overview)
CAUSE_STYLE = {
    CAUSE_CODE: ("\U0001F534", "in the change or its tests"),
    CAUSE_VALUES: ("\U0001F7E0", "to check against expected values"),
    CAUSE_INFRA: ("\U0001F7E1", "infrastructure (rerun)"),
    CAUSE_UNKNOWN: ("\u26AA", "unknown"),
}
# GT verdict -> (icon, short label), ordered from the most to the least severe
VERDICT_STYLE = {
    "pipeline-error": ("\U0001F4A5", "pipeline error"),
    "no-output": ("\U0001F4A5", "no output"),
    "significant": ("\U0001F534", "significant"),
    "framework-error": ("\u26A0\uFE0F", "framework error"),
    "borderline": ("\U0001F7E1", "borderline"),
    "cosmetic": ("\U0001F7E2", "cosmetic"),
    "no-diff": ("\u26AA", "no GT difference"),
}
NO_REPORT_STYLE = ("\U0001F4A5", "no diff report")


@dataclass
class Finding:
    kind: str  # build | test | scan | infra | other
    title: str
    evidence: list = field(default_factory=list)
    hint: str = ""


@dataclass
class JobReport:
    name: str
    url: str
    step: str
    step_url: str
    exit_code: str
    cause: str
    findings: list = field(default_factory=list)
    later_failed: int = 0
    later_steps: list = field(default_factory=list)
    main_history: dict = field(default_factory=dict)


@dataclass
class FailedTest:
    test: str
    label: str
    mode: str
    os_name: str
    duration: str
    gt: dict | None = None
    framework: dict | None = None
    main_history: dict = field(default_factory=dict)

    @property
    def platform(self):
        return f"{self.label}_{self.mode}_{self.os_name}"


@dataclass
class Functional:
    platforms: set = field(default_factory=set)
    failures: list = field(default_factory=list)
    flaky: list = field(default_factory=list)


# --------------------------------------------------------------------------- log helpers

_TS_RE = re.compile(r"^\ufeff?\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(?:\.\d+)?Z ?")
_ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")
_CMD_RE = re.compile(r"^##\[(?:error|warning|group|endgroup|command|notice)\]")
_EXIT_RE = re.compile(r"Process completed with exit code (\d+)")


def clean_log(text):
    return [_ANSI_RE.sub("", _TS_RE.sub("", raw)).rstrip() for raw in text.splitlines()]


_API_TS_RE = re.compile(r"(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d)(?:\.(\d+))?(Z|[+-]\d\d:\d\d)?")


def _parse_ts(value):
    """Naive UTC datetime from an API or log timestamp, None when there is none."""
    match = _API_TS_RE.match((value or "").lstrip("\ufeff"))
    if not match:
        return None
    stamp = datetime.strptime(f"{match[1]}.{(match[2] or '0')[:6].ljust(6, '0')}", "%Y-%m-%dT%H:%M:%S.%f")
    offset = match[3]
    if offset and offset != "Z":
        shift = timedelta(hours=int(offset[1:3]), minutes=int(offset[4:6]))
        stamp = stamp - shift if offset[0] == "+" else stamp + shift
    return stamp


def step_lines(text, step):
    """Lines logged while the failed step ran, so output of other steps is not mistaken for the cause."""
    start, end = _parse_ts(step.get("started_at")), _parse_ts(step.get("completed_at"))
    if not (start and end):
        return clean_log(text)
    slack = timedelta(seconds=2)
    picked, stamp = [], None
    for raw in text.splitlines():
        stamp = _parse_ts(raw) or stamp
        if stamp and start - slack <= stamp <= end + slack:
            picked.append(_ANSI_RE.sub("", _TS_RE.sub("", raw)).rstrip())
    return picked or clean_log(text)


def _plain(line):
    return _CMD_RE.sub("", line)


# Docker BuildKit prefixes every output line with "#<step> <seconds> " (and repeats it without "#<step>" in its summary).
_BUILDKIT_RE = re.compile(r"^(?:#\d+ (?:\d+\.\d+ )?|\d+\.\d+ )")


def _trim(line, limit=MAX_LINE_LEN):
    line = _BUILDKIT_RE.sub("", _plain(line))
    return line if len(line) <= limit else line[: limit - 3] + "..."


def excerpt(lines, idx, before=0, after=0):
    lo, hi = max(0, idx - before), min(len(lines), idx + after + 1)
    return [_trim(line) for line in lines[lo:hi] if line.strip()]


def _unique(items):
    seen, out = set(), []
    for item in items:
        if item not in seen:
            seen.add(item)
            out.append(item)
    return out


def _strip_checkout_prefix(line):
    return re.sub(r"^(?:\./)?(?:dlstreamer-repo/)?", "", line)


def match_signatures(lines, signatures, kind):
    findings = []
    for pattern, title, hint, before in signatures:
        rx = re.compile(pattern)
        hits = [i for i, line in enumerate(lines) if rx.search(line)]
        if not hits:
            continue
        found = rx.search(lines[hits[0]])
        value = (found.group(1) if found.groups() else found.group(0))[:80]
        title = title.replace("{match}", value)
        if len(hits) > 1:
            title += f" (x{len(hits)})"
        findings.append(Finding(kind, title, excerpt(lines, hits[0], before, 1), hint))
    return findings


# --------------------------------------------------------------------------- scan extractors

_PYLINT_RE = re.compile(r"^(?P<file>[^\s:][^:]*):\d+:\d+: [EF]\d{4}: .*$")


def scan_pylint(lines):
    hits = _unique(_strip_checkout_prefix(line) for line in lines if _PYLINT_RE.match(line))
    if not hits:
        return []
    return [Finding(
        "scan", f"pylint: {len(hits)} error/fatal message(s)", hits[:MAX_EVIDENCE_LINES],
        "Only E/F messages fail the job. Reproduce locally: `pylint --rcfile=pylintrc <file>`.")]


_SC_HEAD_RE = re.compile(r"^In (?P<file>\S+) line (?P<line>\d+):$")
_SC_MSG_RE = re.compile(r"(?P<code>SC\d{4}) \((?P<level>error|warning|info|style)\): (?P<msg>.*)$")
_SC_LEVELS = ("error", "warning", "info", "style")


def scan_shellcheck(lines):
    issues, current = [], None
    for line in lines:
        head = _SC_HEAD_RE.match(line)
        if head:
            current = (_strip_checkout_prefix(head["file"]), head["line"])
            continue
        msg = _SC_MSG_RE.search(line)
        if msg and current:
            issues.append((_SC_LEVELS.index(msg["level"]), f"{current[0]}:{current[1]} {msg['code']} "
                           f"({msg['level']}): {msg['msg']}", msg["code"]))
    if not issues:
        return []
    issues = sorted(_unique(issues), key=lambda i: i[0])
    counts = {lvl: sum(1 for i in issues if i[0] == n) for n, lvl in enumerate(_SC_LEVELS)}
    summary = ", ".join(f"{c} {lvl}" for lvl, c in counts.items() if c)
    return [Finding(
        "scan", f"shellcheck: {summary}", [i[1] for i in issues[:MAX_EVIDENCE_LINES]],
        f"Fix the errors first (they fail the job). Rule details: https://www.shellcheck.net/wiki/{issues[0][2]}")]


_YL_FILE_RE = re.compile(r"^(?P<file>(?:\./)?\S+\.ya?ml)$")
_YL_ITEM_RE = re.compile(r"^\s+(?P<pos>\d+:\d+)\s+(?P<level>error|warning)\s+(?P<msg>.*?)\s*$")
# yamllint switches to this format automatically when it detects GitHub Actions.
_YL_GH_GROUP_RE = re.compile(r"^##\[group\](?P<file>\./\S+|\S+\.ya?ml)$")
_YL_GH_ITEM_RE = re.compile(r"^##\[(?P<level>error|warning)\](?P<pos>\d+:\d+) (?P<msg>.*?)\s*$")


def scan_yamllint(lines):
    hits, current = [], None
    for line in lines:
        file_match = _YL_GH_GROUP_RE.match(line) or _YL_FILE_RE.match(line)
        if file_match:
            current = _strip_checkout_prefix(file_match["file"])
            continue
        item = _YL_ITEM_RE.match(line) or _YL_GH_ITEM_RE.match(line)
        if item and current:
            hits.append((item["level"], f"{current}:{item['pos']} {item['level']} {item['msg']}"))
    if not hits:
        return []
    errors = [text for level, text in hits if level == "error"]
    warnings = [text for level, text in hits if level != "error"]
    # Only errors fail the job; warnings are listed only when there is nothing else to show.
    return [Finding(
        "scan", f"yamllint: {len(errors)} error(s), {len(warnings)} warning(s)",
        (errors or warnings)[:MAX_EVIDENCE_LINES], "Reproduce locally: `yamllint -c .yamllint <file>`.")]


_HADOLINT_RE = re.compile(r"^\S+:\d+ (?:DL|SC)\d{4} (?:error|warning|info|style): .*$")


def scan_hadolint(lines):
    hits = _unique(_strip_checkout_prefix(line) for line in lines if _HADOLINT_RE.match(line))
    if not hits:
        return []
    return [Finding("scan", f"hadolint: {len(hits)} finding(s)", hits[:MAX_EVIDENCE_LINES],
                    "Rule details: https://github.com/hadolint/hadolint#rules")]


_BANDIT_ISSUE_RE = re.compile(r"^>> Issue: \[(?P<id>B\d+):(?P<name>[^\]]+)\] (?P<msg>.*)$")
_BANDIT_SEV_RE = re.compile(r"^\s+Severity: (?P<sev>\w+)")
_BANDIT_LOC_RE = re.compile(r"^\s+Location: (?P<loc>\S+)")


def scan_bandit(lines):
    issues, current = [], None
    for line in lines:
        issue = _BANDIT_ISSUE_RE.match(line)
        if issue:
            current = {"id": issue["id"], "name": issue["name"], "msg": issue["msg"], "sev": "?", "loc": "?"}
            issues.append(current)
        elif current:
            sev, loc = _BANDIT_SEV_RE.match(line), _BANDIT_LOC_RE.match(line)
            if sev:
                current["sev"] = sev["sev"]
            if loc:
                current["loc"] = _strip_checkout_prefix(loc["loc"])
    if not issues:
        return []
    evidence = [f"{i['loc']} {i['id']} ({i['name']}) [{i['sev']}] {i['msg']}" for i in issues]
    return [Finding("scan", f"Bandit: {len(issues)} issue(s)", evidence[:MAX_EVIDENCE_LINES],
                    "Fix the code or, if it is a justified false positive, add `# nosec <id>` with a reason.")]


_LICENSE_ERR_RE = re.compile(r"^\s+Error: (?P<msg>.*)$")


def scan_license(lines):
    if not any("Found problems" in line for line in lines):
        return []
    hits, current = [], None
    for line in lines:
        item = _LICENSE_ERR_RE.match(line)
        if item and current:
            hits.append(f"{current}: {item['msg']}")
        elif line and not line[0].isspace() and "/" in line and " " not in line:
            current = _strip_checkout_prefix(line)
    if not hits:
        return []
    return [Finding(
        "scan", f"License header check: {len(hits)} problem(s)", _unique(hits)[:MAX_EVIDENCE_LINES],
        "New .py/.sh/CMake files need the Intel MIT header with the current year; "
        "see rules in .github/actions/common/license-namespace-checker/rules-checker.py.")]


SCAN_SIGNATURES = [
    (r"There are problems with code styles", "clang-format: files are not formatted",
     "Download artifact `DLS_code-style-check-report` (diff.html) to see the exact changes, "
     "or run clang-format with the repo .clang-format on the changed C/C++ files.", 0),
    (r"(\S+): (.+) FOUND$", "ClamAV detected a threat in {match}",
     "Treat as a real finding until proven otherwise; see the ClamAV report artifact.", 0),
]

_TRIVY_RE = re.compile(r"(CVE-\d{4}-\d{4,}|AVD-[A-Z]+-\d{4}|\bDS-?\d{3,4}\b)")


def scan_trivy(lines):
    hits = [_trim(line) for line in lines if _TRIVY_RE.search(line) and re.search(r"\b(HIGH|CRITICAL)\b", line)]
    hits = _unique(hits)
    if not hits:
        return []
    return [Finding("scan", f"Trivy: {len(hits)} HIGH/CRITICAL finding(s)", hits[:MAX_EVIDENCE_LINES],
                    "Full reports are in the trivy-DLS_* artifacts. Update the base image/package or add a justified ignore.")]


def scan_extractors(lines):
    findings = []
    for fn in (scan_pylint, scan_shellcheck, scan_yamllint, scan_hadolint, scan_bandit, scan_license, scan_trivy):
        findings.extend(fn(lines))
    findings.extend(match_signatures(lines, SCAN_SIGNATURES, "scan"))
    return findings


# --------------------------------------------------------------------------- build extractors

_GCC_RE = re.compile(r"^[^\s:][^:]*:\d+(?::\d+)?: (?:fatal )?error: .+$")
_MSVC_RE = re.compile(r"^.+\(\d+(?:,\d+)?\): (?:fatal )?error (?:C|LNK)\d+: .+$")

BUILD_SIGNATURES = [
    (r"CMake Error", "CMake configuration error",
     "The first CMake error is the root cause; check CMakeLists.txt and missing dependencies.", 1),
    (r"undefined reference to|ld: cannot find -l|\bLNK\d{4}\b", "Linker error",
     "Missing library or source file in the target; check target_link_libraries/CMake lists.", 1),
    (r"E: Unable to locate package|E: Package .* has no installation candidate|No match for argument|"
     r"Unable to find a match", "Package not found in the distro repository",
     "Check the package name/version for this distro release (or a mirror outage if it worked before).", 1),
    (r"ERROR: failed to solve|did not complete successfully", "Docker build step failed",
     "The failing RUN command and its output are right above this line in the log.", 0),
    (r"vcpkg.*(?:error|failed)|error: building .* failed", "vcpkg dependency build failed",
     "Open the vcpkg log mentioned near this line; usually a port/triplet or network issue.", 2),
    (r"ninja: build stopped|make(?:\[\d+\])?: \*\*\* .* Error \d+", "Build tool reported failure",
     "Look for the first 'error:' above this line; later errors are usually consequences.", 3),
]


def build_extractors(lines):
    findings = []
    compiler = _unique(_trim(line) for line in lines if _GCC_RE.match(line) or _MSVC_RE.match(line))
    if compiler:
        findings.append(Finding(
            "build", f"Compilation failed: {len(compiler)} distinct error(s)", compiler[:MAX_EVIDENCE_LINES],
            "Fix the first error; later ones are often follow-ups. Reproduce: make build (or the docker build for this job)."))
    findings.extend(match_signatures(lines, BUILD_SIGNATURES, "build"))
    return findings


# --------------------------------------------------------------------------- test extractors

_GTEST_FAILED_RE = re.compile(r"^\[\s+FAILED\s+\] (\S+\.\S+?)(?: \(\d+ ms\))?$")
_GTEST_LOC_RE = re.compile(r"^[^\s:][^:]*:\d+: Failure$")
_PYTEST_FAILED_RE = re.compile(r"^FAILED (\S+)(?: - (.*))?$")
_UNITTEST_RE = re.compile(r"^(?:FAIL|ERROR): (test\w*) \((\S+)\)")
_CTEST_RE = re.compile(r"^\s*\d+ - (\S+) .*\(Failed\)")

TEST_SIGNATURES = [
    (r"Caught a segmentation fault while loading plugin file",
     "GStreamer plugin scanner crashed while loading a plugin",
     "A plugin .so crashes on load (file named in the evidence): check its dependencies (ldd), ABI mismatch with "
     "the runtime, stale registry cache.", 1),
    (r"Segmentation fault|\(core dumped\)", "Process crashed (segmentation fault)",
     "Reproduce under gdb; see the lines above for the last operation before the crash.", 3),
    (r"no element \"([^\"]+)\"", "GStreamer element not found: {match}",
     "Plugin not installed or not on GST_PLUGIN_PATH; check setup_dls_env.sh and `gst-inspect-1.0 <element>`.", 1),
    (r"not-negotiated", "GStreamer caps negotiation failed",
     "Incompatible caps between two elements (format/memory type/device); see the pipeline and the previous element.", 3),
    (r"terminate called after throwing an instance of '([^']+)'", "Unhandled C++ exception: {match}",
     "See the 'what():' line right after this message.", 0),
    (r"(?:Cannot|Could not|Failed to) (?:open|read|find|load) (?:file|model|resource)[^\n]*", "Input file/model could not be opened",
     "Check MODELS_PATH / VIDEO_INPUTS_PATH and that the model download job produced the file.", 1),
    (r"TimeoutExpired|timed out after|Timeout was reached", "Operation timed out",
     "Slow device/runner or a hung pipeline; compare with the same test on main before assuming a regression.", 2),
]


def test_extractors(lines):
    findings = []
    names = [m[1] for m in (_GTEST_FAILED_RE.match(line) for line in lines) if m]
    names += [m[1] for m in (_PYTEST_FAILED_RE.match(line) for line in lines) if m]
    names += [f"{m[2]}.{m[1]}" for m in (_UNITTEST_RE.match(line) for line in lines) if m]
    names += [m[1] for m in (_CTEST_RE.match(line) for line in lines) if m]
    names = _unique(names)
    if names:
        evidence = names[:MAX_EVIDENCE_LINES]
        for i, line in enumerate(lines):
            if _GTEST_LOC_RE.match(line) and len(evidence) < MAX_EVIDENCE_LINES + 4:
                evidence.extend(excerpt(lines, i, 0, 2))
        findings.append(Finding("test", f"Unit tests failed: {len(names)}", evidence,
                                "Run the failing test locally with the same arguments; the lines show the failed check."))
    findings.extend(match_signatures(lines, TEST_SIGNATURES, "test"))
    return findings


# --------------------------------------------------------------------------- infra / other signatures

INFRA_SIGNATURES = [
    (r"No space left on device", "Runner ran out of disk space",
     "Infrastructure problem: rerun the failed job; if it repeats, the runner needs cleanup.", 1),
    (r"Could not resolve host|Temporary failure in name resolution|Connection reset by peer|"
     r"Connection timed out|TLS handshake timeout|Read timed out|503 Service Unavailable|"
     r"Hash Sum mismatch", "Network or mirror problem",
     "Likely transient: rerun the failed job. If it repeats, check the service/mirror named near this line.", 2),
    (r"E: Failed to fetch https?://([^/\s]+)", "Package repository unavailable: {match}",
     "apt could not download from this host (5xx/404 mean the repository or a pinned snapshot is the problem, "
     "not the code). Rerun once; if it repeats, check the repository URL/snapshot date in the Dockerfile.", 4),
    (r"toomanyrequests|rate limit exceeded|429 Too Many Requests", "Rate limit hit",
     "Transient or quota issue on a registry/API: rerun later; consider using the cached image/mirror.", 1),
    (r"requested access to the resource is denied|unauthorized: authentication required", "Registry access denied",
     "Expected for PRs from forks (no access to private cache/registry); otherwise check token permissions.", 1),
    (r"HfHubHTTPError|huggingface\.co.*(?:error|failed)|Repository Not Found for url", "Model download from Hugging Face failed",
     "Usually transient or a renamed/removed model repository; verify the model id.", 1),
    (r"The runner has received a shutdown signal|lost communication with the server|"
     r"The self-hosted runner: .* lost", "Runner was lost during the job",
     "Infrastructure problem: rerun the failed job.", 1),
    (r"Out of memory|oom-kill|exit code 137|\bKilled\b$", "Process killed (probably out of memory)",
     "Reduce parallelism or check memory use of the step; rerun to see if it repeats.", 2),
]

OTHER_SIGNATURES = [
    (r"^❌ Docker image size check failed", "Docker image size outside the allowed range",
     "The size table is in this job's step summary. If the growth is intentional, a maintainer must update "
     "the EXPECTED_SIZE_MB_* repository variable.", 0),
]


_SIZE_CURRENT_RE = re.compile(r"^\s*CURRENT_IMAGE_SIZE_(U\d+):\s*(\d+)\s*$")
_SIZE_EXPECTED_RE = re.compile(r"^\s*EXPECTED_SIZE_MB_(?:DEV|DEB)_(U\d+):\s*(\d+)\s*$")
_SIZE_THRESHOLD_RE = re.compile(r"^\s*THRESHOLD_SIZE_MB:\s*\"?(\d+)")


def size_check_evidence(lines):
    """Image sizes are only in the step summary, but the step's env block (printed in the log) has the inputs."""
    current, expected, threshold = {}, {}, None
    for line in lines:
        match = _SIZE_CURRENT_RE.match(line)
        if match:
            current[match[1]] = int(match[2])
        match = _SIZE_EXPECTED_RE.match(line)
        if match:
            expected[match[1]] = int(match[2])
        match = _SIZE_THRESHOLD_RE.match(line)
        if match:
            threshold = int(match[1])
    out = []
    for key in sorted(current):
        if key in expected:
            diff = current[key] - expected[key]
            limit = f", allowed +/-{threshold} MB" if threshold is not None else ""
            outside = " <-- outside range" if threshold is not None and abs(diff) > threshold else ""
            out.append(f"{key}: current {current[key]} MB, expected {expected[key]} MB, diff {diff:+d} MB{limit}{outside}")
    return sorted(out, key=lambda line: "<-- outside range" not in line)


def generic_failure(lines):
    errors = [i for i, line in enumerate(lines) if line.startswith("##[error]")]
    real = [i for i in errors if not _EXIT_RE.search(lines[i])]
    anchor = (real or errors or [len(lines) - 1])[0] if lines else 0
    evidence = excerpt(lines, anchor, 12, 0)
    evidence += [_trim(lines[i]) for i in real[:3] if _trim(lines[i]) not in evidence]
    return Finding("other", GENERIC_TITLE, evidence,
                   "Open the failed step in the job log; the lines above are the output just before the failure.")


# --------------------------------------------------------------------------- functional tests / GT

_RESULT_FILE_RE = re.compile(
    r"DLS_functional_tests_(?P<label>.+)_(?P<mode>docker|on_host)_(?P<os>[A-Za-z]+\d+)_results"
    r"(?:_(?P<kind>initial|final))?\.txt$")
_FAIL_RE = re.compile(r"^\[! FAIL !\]\s+(\S+)(?:\s+\(([^)]*)\))?")
_FLAKY_RE = re.compile(r"^\[flaky\]\s+(\S+)")

VERDICT_TEXT = {
    "no-diff": "No difference to GT in the compared frames: the failure is probably not about detection content "
               "(crash, timeout, missing frames or another comparison criterion) - check the test log.",
    "no-output": "The test produced no detections at all, so nothing matched the GT: it most likely crashed or "
                 "could not read its input - check the test log, not the GT.",
    "cosmetic": "Same objects in (almost) every frame, only small box/confidence drift above the comparator "
                "thresholds - typical numeric noise (driver/OpenVINO/decoder change). Refreshing the GT is likely "
                "safe if the PR can explain it.",
    "borderline": "Boxes are visibly displaced or a few detections appear/disappear (often low-confidence ones "
                  "around the threshold). Review the top frames in the diff report before refreshing the GT.",
    "significant": "Substantial change of results (see missed/extra counts) - likely a real behaviour change (model, "
                   "pre/post-processing, decode, element properties) unless the PR intends it.",
    "pipeline-error": "The pipeline failed before any comparison, so the GT is not involved - fix the cause shown "
                      "(missing input, crash, timeout).",
    "framework-error": "The framework reported an error that is not a detection mismatch - see the message in the "
                       "framework report (JUnit XML in the results artifact).",
}

_FW_FRAMES_RE = re.compile(r"frames failed/compared (\d+)/(\d+) \(([\d.]+)%\)")
_FW_PAIRS_RE = re.compile(r"bbox pairs failed/compared (\d+)/(\d+) \(([\d.]+)%\)")
_FW_ROW_RE = re.compile(r"\|\s*(-?\d+(?:\.\d+)?)\s*\|\s*(-?\d+(?:\.\d+)?)\s*\|\s*(-?\d+(?:\.\d+)?)\s*\|"
                        r"\s*(\w+)\s*\|\s*(\w+)\s*\|\s*(\d+)\s*\|")


def _pipeline_cause(text):
    missing = re.search(r'No such file "([^"]+)"', text)
    if missing:
        return f"input file not found: {missing[1]}"
    code = re.search(r"Process return code (-?\d+)", text)
    error = re.search(r"ERROR: (.{1,160}?)(?: Additional debug info| ERROR:|$)", text)
    parts = ([f"pipeline exited with code {code[1]}"] if code else []) + ([error[1]] if error else [])
    return ": ".join(parts) or text[:160]


def parse_framework_failure(message):
    """Parse the failure text the test framework wrote to its JUnit XML report."""
    text = re.sub(r"\s+", " ", message or "").strip()
    frames = _FW_FRAMES_RE.search(text)
    if frames:
        pairs = _FW_PAIRS_RE.search(text)
        rows = [{"gt_prob": float(m[1]), "pred_prob": float(m[2]), "iou": float(m[3]),
                 "iou_ok": m[4].lower() in ("true", "1"), "prob_ok": m[5].lower() in ("true", "1")}
                for m in _FW_ROW_RE.finditer(text)]
        return {"kind": "comparison", "frames_failed": int(frames[1]), "frames_total": int(frames[2]),
                "frames_pct": float(frames[3]),
                "pairs_failed": int(pairs[1]) if pairs else None, "pairs_total": int(pairs[2]) if pairs else None,
                "pairs_pct": float(pairs[3]) if pairs else None, "rows": rows}
    if text.startswith("Process return code") or "pipeline doesn't want to preroll" in text:
        return {"kind": "pipeline-error", "cause": _pipeline_cause(text), "message": text[:400]}
    return {"kind": "other", "cause": text[:200], "message": text[:400]}


def classify_framework(fw, summary_gt=None):
    """Verdict from what the framework itself decided; the diff report only refines the magnitude."""
    if fw["kind"] != "comparison":
        verdict = "pipeline-error" if fw["kind"] == "pipeline-error" else "framework-error"
        return {"verdict": verdict, "text": VERDICT_TEXT[verdict], "details": fw["cause"], "metrics": {},
                "source": "framework"}

    rows = fw["rows"]
    extra = sum(1 for r in rows if r["gt_prob"] < 0)
    missed = sum(1 for r in rows if r["pred_prob"] < 0)
    matched = [r for r in rows if r["gt_prob"] >= 0 and r["pred_prob"] >= 0]
    geometry = [r["iou"] for r in matched if not r["iou_ok"]]
    confidence = [abs(r["gt_prob"] - r["pred_prob"]) for r in matched if not r["prob_ok"]]
    metrics = (summary_gt or {}).get("metrics") or {}
    min_iou = metrics.get("min_iou") if metrics.get("min_iou") is not None else (min(geometry) if geometry else None)
    max_delta = (metrics.get("max_conf_delta") if metrics.get("max_conf_delta") is not None
                 else (max(confidence) if confidence else None))
    failed_ratio = fw["frames_failed"] / fw["frames_total"] if fw["frames_total"] else 1.0

    if extra or missed:
        verdict = "borderline" if failed_ratio <= BORDERLINE_MAX_BAD_FRAME_RATIO else "significant"
    elif ((min_iou is None or min_iou >= COSMETIC_MIN_IOU)
          and (max_delta is None or max_delta <= COSMETIC_MAX_CONF_DELTA)):
        verdict = "cosmetic"
    elif min_iou is None or min_iou >= BORDERLINE_MIN_IOU:
        verdict = "borderline"
    else:
        verdict = "significant"

    parts = [f"{fw['frames_failed']}/{fw['frames_total']} frames failed ({fw['frames_pct']:g}%)"]
    if fw["pairs_failed"] is not None:
        parts.append(f"{fw['pairs_failed']}/{fw['pairs_total']} pairs failed")
    kinds = []
    if extra:
        kinds.append(f"{extra} extra detection(s)")
    if missed:
        kinds.append(f"{missed} missed detection(s)")
    if geometry:
        kinds.append(f"{len(geometry)} with IoU below the limit (min {min(geometry):.2f})")
    if confidence:
        kinds.append(f"{len(confidence)} with confidence drift (max {max(confidence):.2f})")
    if kinds:
        parts.append(f"first {len(rows)} failing pairs: " + ", ".join(kinds))
    return {"verdict": verdict, "text": VERDICT_TEXT[verdict], "details": "; ".join(parts),
            "metrics": {"frames_failed": fw["frames_failed"], "frames_total": fw["frames_total"],
                        "min_iou": min_iou, "max_conf_delta": max_delta},
            "source": "framework"}


def _read_junit_failures(xml_path):
    """Failure message per test-set name from the framework's JUnit XML."""
    try:
        root = ET.parse(xml_path).getroot()  # nosec B314 - our own CI artifact; expat limits entity expansion
    except (OSError, ET.ParseError):
        return {}
    out = {}
    for suite in root.iter("testsuite"):
        for case in suite.iter("testcase"):
            failure = case.find("failure")
            if failure is not None:
                out.setdefault(suite.get("name", ""), failure.get("message") or failure.text or "")
    return out


def classify_gt(frames):
    total = len(frames)
    diffing = [f for f in frames if (f.get("severity") or 0) > 1e-9]
    missed = sum(int(f.get("unmatched_gt") or 0) for f in frames)
    extra = sum(int(f.get("unmatched_pred") or 0) for f in frames)
    bad_frames = sum(1 for f in frames if f.get("unmatched_gt") or f.get("unmatched_pred"))
    pairs = [p for f in frames for p in f.get("pairs", [])]
    ious = [p["iou"] for p in pairs if isinstance(p.get("iou"), (int, float))]
    deltas = [abs(p["gt_prob"] - p["pred_prob"]) for p in pairs
              if isinstance(p.get("gt_prob"), (int, float)) and isinstance(p.get("pred_prob"), (int, float))
              and p["gt_prob"] >= 0 and p["pred_prob"] >= 0]
    min_iou = min(ious) if ious else None
    max_delta = max(deltas) if deltas else None
    unmatched = missed + extra

    metrics = {"frames": total, "frames_with_diff": len(diffing), "missed": missed, "extra": extra,
               "frames_with_unmatched": bad_frames, "min_iou": min_iou, "max_conf_delta": max_delta}
    parts = [f"{len(diffing)}/{total} frames differ"]
    if unmatched:
        parts.append(f"missed {missed}, extra {extra} boxes in {bad_frames} frame(s)")
    if min_iou is not None:
        parts.append(f"min IoU {min_iou:.2f}")
    if max_delta is not None:
        parts.append(f"max confidence delta {max_delta:.2f}")
    details = "; ".join(parts)

    if not diffing:
        verdict = "no-diff"
    elif missed and not extra and not pairs:
        verdict = "no-output"
    elif ((unmatched == 0 or (total and bad_frames / total <= COSMETIC_MAX_BAD_FRAME_RATIO))
          and (min_iou is None or min_iou >= COSMETIC_MIN_IOU)
          and (max_delta is None or max_delta <= COSMETIC_MAX_CONF_DELTA)):
        verdict = "cosmetic"
    elif (total and bad_frames / total <= BORDERLINE_MAX_BAD_FRAME_RATIO
          and (min_iou is None or min_iou >= BORDERLINE_MIN_IOU)):
        verdict = "borderline"
    else:
        verdict = "significant"
    return {"verdict": verdict, "text": VERDICT_TEXT[verdict], "details": details, "metrics": metrics,
            "source": "diff-report"}


def _read_lines(path):
    with open(path, encoding="utf-8", errors="replace") as handle:
        return [line.rstrip("\n") for line in handle]


def collect_functional(artifacts_dir):
    result = Functional()
    if not artifacts_dir or not os.path.isdir(artifacts_dir):
        return result

    chosen = {}
    for path in glob.glob(os.path.join(artifacts_dir, "**", "*.txt"), recursive=True):
        match = _RESULT_FILE_RE.search(os.path.basename(path))
        if not match:
            continue
        key = (match["label"], match["mode"], match["os"])
        if key not in chosen or match["kind"] == "final":
            chosen[key] = path

    summaries = {}
    for path in glob.glob(os.path.join(artifacts_dir, "**", "summary.json"), recursive=True):
        parts = os.path.normpath(path).split(os.sep)
        if len(parts) >= 3:
            summaries[(parts[-3], parts[-2])] = path

    for (label, mode, os_name), path in sorted(chosen.items()):
        result.platforms.add(f"{label}_{mode}_{os_name}")
        junit = _read_junit_failures(os.path.splitext(path)[0] + ".xml")
        for line in _read_lines(path):
            fail, flaky = _FAIL_RE.match(line), _FLAKY_RE.match(line)
            if flaky:
                result.flaky.append(f"{flaky[1]} ({label}_{mode}_{os_name})")
            if not fail:
                continue
            failure = FailedTest(fail[1], label, mode, os_name, fail[2] or "")
            summary_path = summaries.get((failure.test, f"{label}_on_host_{os_name}"))
            if summary_path:
                try:
                    with open(summary_path, encoding="utf-8") as handle:
                        failure.gt = classify_gt(json.load(handle))
                except (OSError, ValueError):
                    failure.gt = None
            if junit.get(failure.test):
                failure.framework = parse_framework_failure(junit[failure.test])
                failure.gt = classify_framework(failure.framework, failure.gt)
            result.failures.append(failure)
    return result


# --------------------------------------------------------------------------- job analysis

def job_categories(name, step):
    prefix = name.split(":", 1)[0].upper() if ":" in name else ""
    cats = {c for key, c in (("SCAN", "scan"), ("BUILD", "build"), ("TEST", "test")) if key in prefix}
    lowered = (step or "").lower()
    if "test" in lowered:
        cats.add("test")
    if any(word in lowered for word in ("build", "compile", "install")):
        cats.add("build")
    return cats or {"build", "test", "scan"}


def failed_step(job):
    for step in job.get("steps") or []:
        if step.get("conclusion") == "failure":
            return step
    return {}


def _is_wrapper(finding):
    return finding.title.split(" (x")[0] in WRAPPER_TITLES


def _is_demoted(finding, infra_found):
    return _is_wrapper(finding) or (infra_found and finding.title.split(" (x")[0] in CONSEQUENCE_TITLES)


def functional_job_platform(name):
    match = re.search(r"(?:^| / )DLS BUILD & TEST: \.deb pkgs & img / \[([^\]]+)\] Build and [Tt]est (\S+) \.debs & deb imgs$", name)
    return (match[1], match[2].lower()) if match else None


def analyze_job(job, lines, functional):
    step = failed_step(job)
    name = job.get("name", "?")
    cats = job_categories(name, step.get("name"))

    findings = []
    if "scan" in cats:
        findings += scan_extractors(lines)
    if "build" in cats:
        findings += build_extractors(lines)
    if "test" in cats:
        findings += test_extractors(lines)

    platform = functional_job_platform(name)
    matched = [failure for failure in functional.failures if (failure.label, failure.os_name.lower()) == platform]
    if matched:
        names = ", ".join(f.test for f in matched[:3]) + (", ..." if len(matched) > 3 else "")
        findings.insert(0, Finding(
            "test", f"{len(matched)} functional test(s) failed: {names}",
            [f"{f.test} ({f.mode})" + (f" - {f.gt['verdict'].upper()}" if f.gt else "")
             for f in matched[:MAX_EVIDENCE_LINES]],
            "Details and GT verdicts are in the 'Functional test failures' section."))

    infra = match_signatures(lines, INFRA_SIGNATURES, "infra")
    findings += infra
    findings += match_signatures(lines, OTHER_SIGNATURES, "other")

    sizes = size_check_evidence(lines)
    for finding in findings:
        if sizes and finding.title.startswith("Docker image size"):
            finding.evidence = sizes
        if infra and finding.title.split(" (x")[0] in CONSEQUENCE_TITLES:
            finding.hint = "Probably a consequence of the repository outage above, not a wrong package name."

    code_findings = [f for f in findings if f.kind in ("build", "test", "scan") and not _is_demoted(f, bool(infra))]
    if any(f.title.startswith("Compilation failed") for f in findings):
        findings = [f for f in findings if f.title.split(" (x")[0] != "Build tool reported failure"]
    if not findings:
        findings.append(generic_failure(lines))

    if code_findings:
        cause = CAUSE_CODE
    elif infra:
        cause = CAUSE_INFRA
    elif any(f.kind == "other" and f.title != GENERIC_TITLE for f in findings):
        cause = CAUSE_VALUES
    else:
        cause = CAUSE_UNKNOWN

    def order(finding):
        kind_rank = -1 if (cause == CAUSE_INFRA and finding.kind == "infra") else KIND_ORDER[finding.kind]
        return (_is_demoted(finding, bool(infra)), kind_rank)

    findings.sort(key=order)

    failed_steps = [s for s in job.get("steps") or [] if s.get("conclusion") == "failure"]
    exit_code = next((m[1] for m in (_EXIT_RE.search(line) for line in reversed(lines)) if m), "")
    url = job.get("html_url", "")
    step_url = f"{url}#step:{step['number']}:1" if url and step.get("number") else url
    return JobReport(name, url, step.get("name", ""), step_url, exit_code, cause, findings[:MAX_FINDINGS_PER_JOB],
                     max(len(failed_steps) - 1, 0), [s.get("name", "?") for s in failed_steps[1:]])


# --------------------------------------------------------------------------- rendering

def _cell(text):
    text = re.sub(r"\s+", " ", str(text)).replace("|", "\\|").replace("<", "&lt;").replace(">", "&gt;")
    return text.replace("`", "'")


def _fence(lines):
    body = "\n".join(lines)
    longest = max((len(m) for m in re.findall(r"`+", body)), default=0)
    ticks = "`" * max(3, longest + 1)
    return f"{ticks}\n{body}\n{ticks}"


def _html(text):
    return html.escape(re.sub(r"\s+", " ", str(text)), quote=False)


def _shorten(text, limit):
    text = re.sub(r"\s+", " ", str(text)).strip()
    return text if len(text) <= limit else text[: limit - 3] + "..."


def _plural(count, noun):
    return f"{count} {noun}" + ("" if count == 1 else "s")


def cause_icon(cause):
    return CAUSE_STYLE.get(cause, CAUSE_STYLE[CAUSE_UNKNOWN])[0]


def verdict_style(gt):
    return VERDICT_STYLE.get(gt["verdict"], NO_REPORT_STYLE) if gt else NO_REPORT_STYLE


def overview(causes, verdicts):
    """Counts per category as markdown lines; a verdict of None means the test has no diff report."""
    lines = []
    if causes:
        counts = [(CAUSE_STYLE[c], causes.count(c)) for c in CAUSE_STYLE if c in causes]
        lines.append(f"**{_plural(len(causes), 'failed job')}:** "
                     + " · ".join(f"{icon} {n} {label}" for (icon, label), n in counts))
    if verdicts:
        counts = [(VERDICT_STYLE.get(v, NO_REPORT_STYLE), verdicts.count(v)) for v in (*VERDICT_STYLE, None)
                  if v in verdicts]
        lines.append(f"**{_plural(len(verdicts), 'failed functional test')}:** "
                     + " · ".join(f"{icon} {n} {label}" for (icon, label), n in counts))
    return lines


def _overview_of(reports, functional):
    return overview([r.cause for r in reports],
                    [f.gt["verdict"] if f.gt else None for f in functional.failures])


def _run_header(info, omitted):
    sha = (info.get("sha") or "")[:8]
    parts = [f"[run {info['run_id']}]({info['run_url']})" if info.get("run_url") else ""]
    if sha:
        parts.append(f"commit `{sha}`")
    if omitted:
        parts.append(f"{omitted} derived status-check job(s) omitted")
    return " · ".join(p for p in parts if p)


def _problem(rep):
    return rep.findings[0].title if rep.findings else ""


def history_text(history):
    """One line on how often the same job or test failed on the base branch recently; empty without data."""
    if not history or not history.get("runs"):
        return ""
    failed, runs = history.get("failed", 0), history["runs"]
    if failed:
        text = f"also failing on main: {failed} of the last {runs} runs" + (" (latest too)" if history.get("latest") else " (latest passed)")
    else:
        text = f"not failing on main (last {runs} runs)"
    if history.get("flaky"):
        text += f", flaky in {history['flaky']}"
    return text


def worst_history(items):
    """History of the item that failed most often on the base branch."""
    return max((i.main_history for i in items), key=lambda h: h.get("failed", 0), default={})


def apply_history(reports, functional, summary):
    """Attach the base-branch history (see history.py) to the job reports and the failed tests."""
    runs = (summary or {}).get("runs") or 0
    if not runs:
        return
    latest_jobs, latest_tests = set(summary.get("latest_failed_jobs", [])), set(summary.get("latest_failed_tests", []))
    for rep in reports:
        rep.main_history = {"failed": summary["jobs"].get(rep.name, 0), "runs": runs, "latest": rep.name in latest_jobs}
    for failure in functional.failures:
        key = f"{failure.test}|{failure.label}_{failure.mode}"
        failure.main_history = {"failed": summary["tests"].get(key, 0), "runs": runs, "latest": key in latest_tests,
                                "flaky": summary["flaky"].get(failure.test, 0)}


def _history_note(history):
    text = history_text(history)
    return f"<br><sub>{_cell(text)}</sub>" if text else ""


def _glance(reports):
    out = ["### At a glance", "", "| Job | Problem | Likely cause |", "|---|---|---|"]
    for rep in reports:
        problem = f"**{_cell(_problem(rep))}**"
        evidence = rep.findings[0].evidence if rep.findings else []
        if evidence and "functional test(s) failed" not in _problem(rep):
            problem += f"<br><sub>{_cell(_shorten(evidence[0], MAX_GLANCE_EVIDENCE))}</sub>"
        out.append(f"| {cause_icon(rep.cause)} [{_cell(rep.name)}]({rep.url}) | {problem} | "
                   f"{_cell(rep.cause)}{_history_note(rep.main_history)} |")
    return out + [""]


def _details(summary, body):
    return ["<details>", f"<summary>{summary}</summary>", ""] + body + ["", "</details>", ""]


def failure_group_key(test, mode, gt):
    """Failures with the same test, mode, verdict and numbers on several platforms share one cause."""
    gt = gt or {}
    return test, mode, gt.get("verdict"), gt.get("details")


def _verdict_rank(failure):
    order = [*VERDICT_STYLE, None]
    verdict = failure.gt["verdict"] if failure.gt else None
    crash_like = verdict in ("pipeline-error", "no-output", None)
    return (0 if crash_like else 1, order.index(verdict) if verdict in order else len(order))


def _visual_cell(members, visual):
    links = []
    for member in sorted(members, key=lambda m: m.platform):
        anchor = visual["anchors"].get(f"{member.test}|{member.label}_{member.mode}")
        if anchor:
            links.append(f"[{_cell(member.label)}]({visual['url']}#{anchor})")
    return " ".join(links) or "-"


def _functional_section(functional, visual=None):
    if not functional.failures and not functional.flaky:
        return []
    out = []
    if functional.failures:
        columns = ["Test", "Platforms", "GT verdict", "Details", "Scope"] + (["Frames"] if visual else [])
        out += ["### Functional test failures", "", "| " + " | ".join(columns) + " |", "|" + "---|" * len(columns)]
        groups = {}
        for failure in functional.failures:
            groups.setdefault(failure_group_key(failure.test, failure.mode, failure.gt), []).append(failure)
        ordered = sorted(groups.values(), key=lambda g: (_verdict_rank(g[0]), g[0].test, g[0].platform))
        rows = 0
        for members in ordered:
            if rows >= MAX_TABLE_ROWS:
                break
            failure = members[0]
            platforms = ", ".join(sorted({m.platform for m in members}))
            failed_in_mode = len({f.platform for f in functional.failures if f.test == failure.test
                                  and f.mode == failure.mode})
            total_in_mode = sum(1 for p in functional.platforms if f"_{failure.mode}_" in p)
            scope = f"{failed_in_mode}/{total_in_mode} {failure.mode} platform(s)" + _history_note(worst_history(members))
            gt = failure.gt
            icon, _label = verdict_style(gt)
            verdict = f"{icon} **{gt['verdict'].upper()}**" if gt else f"{icon} **NO REPORT**"
            details = gt["details"] if gt else "test most likely crashed or produced no output - see the test log"
            frames = f" {_visual_cell(members, visual)} |" if visual else ""
            out.append(f"| `{_cell(failure.test)}` | {_cell(platforms)} | {verdict} | {_cell(details)} | {scope} |{frames}")
            rows += 1
        if len(ordered) > rows:
            out.append(f"\n...and {len(ordered) - rows} more row(s) in triage.json.")
        out.append("")

        explained = {}
        for failure in functional.failures:
            if failure.gt:
                explained.setdefault(failure.gt["verdict"], failure.gt["text"])
        help_lines = [f"- {VERDICT_STYLE.get(v, NO_REPORT_STYLE)[0]} **{v.upper()}**: {text}"
                      for v, text in explained.items()]
        help_lines += ["", "More information: artifact `DIFF_REPORTS_DLS_functional_tests` -> "
                       "`<test>/<platform>/index.html` (side-by-side frames) and `gt_update_proposals/` (drop-in GT "
                       "files if the change is intended); per-platform `DLS_functional_tests_*_results` artifacts "
                       "hold the full result tables."]
        out += _details("How to read the GT verdicts", help_lines)
    if functional.flaky:
        out += ["Flaky (failed, then passed on retry): " + ", ".join(f"`{_cell(f)}`" for f in functional.flaky[:15]), ""]
    return out


def render(reports, functional, info, omitted, visual=None):
    out = [MARKER, "## \U0001F50E CI failure triage", "", _run_header(info, omitted), ""]
    if not reports:
        return "\n".join(out + ["No failed jobs."]) + "\n"
    for line in _overview_of(reports, functional):
        out += [line, ""]
    out += [AI_SLOT_START + AI_SLOT_END, ""]
    out += _glance(reports)
    out += _functional_section(functional, visual)

    out += ["### Details per job (click to expand)", ""]
    groups = {}
    for rep in reports:
        key = group_key(rep)
        if key:
            groups.setdefault(key, []).append(rep)
    done = set()
    for rep in reports:
        key = group_key(rep)
        members = groups.get(key, []) if key else []
        if len(members) < 2:
            out += _details(f"{cause_icon(rep.cause)} <b>{_html(rep.name)}</b> - {_html(_problem(rep))}",
                            [_job_line(rep), ""] + _render_findings(rep.findings))
        elif key not in done:
            done.add(key)
            title = members[0].findings[0].title.split(" (x")[0]
            body = [f"- [{_cell(m.name)}]({m.step_url}) - {_job_line(m, link=False)}" for m in members]
            body += [""] + _render_findings(members[0].findings)
            out += _details(f"{cause_icon(rep.cause)} <b>Same root cause in {len(members)} jobs:</b> {_html(title)}",
                            body)
    out += ["---", "_Generated automatically from job logs and test reports (no AI model involved). "
            "Verify before acting; the job log remains the source of truth._"]
    return "\n".join(out) + "\n"


def render_comment(reports, functional, info, omitted, visual=None):
    """Short PR comment: counts and one line per failed job, replaced by the AI assessment when there is one."""
    out = [MARKER, "## \U0001F50E CI failure triage", "", _run_header(info, omitted), ""]
    for line in _overview_of(reports, functional):
        out += [line, ""]
    out.append(AI_SLOT_START)
    for rep in reports[:MAX_COMMENT_JOBS]:
        out.append(f"- {cause_icon(rep.cause)} **{_cell(rep.name)}** - {_cell(_problem(rep))}")
    if len(reports) > MAX_COMMENT_JOBS:
        out.append(f"- ...and {len(reports) - MAX_COMMENT_JOBS} more")
    out += [AI_SLOT_END, ""]
    if visual:
        out += [f"Frames of the failed functional tests (groundtruth vs test output): [visual report]({visual['url']}).", ""]
    where = f"[run summary]({info['run_url']})" if info.get("run_url") else "run summary"
    out.append(f"Evidence, GT details and next steps: {where} (job \"CI failure triage\") "
               "and the `DLS_ci-failure-triage` artifact.")
    return "\n".join(out) + "\n"


_SRC_LOC_RE = re.compile(r"((?:src|include|tests|samples|python)/[^\s:()]+?)[:(](\d+)")


def group_key(report):
    """Jobs with the same compiler error location or the same repository outage share one section."""
    if not report.findings:
        return None
    first = report.findings[0]
    if first.title.startswith("Compilation failed") and first.evidence:
        match = _SRC_LOC_RE.search(first.evidence[0].replace("\\", "/"))
        return f"compile:{match[1]}:{match[2]}" if match else None
    if first.kind == "infra":
        return "infra:" + first.title.split(" (x")[0]
    return None


def _job_line(rep, link=True):
    parts = []
    if link:
        parts.append(f"Failed step: [{_cell(rep.step or 'unknown')}]({rep.step_url})")
    else:
        parts.append(f"failed step `{_cell(rep.step or 'unknown')}`")
    if rep.exit_code:
        parts.append(f"exit code {rep.exit_code}")
    if rep.later_failed:
        shown = ", ".join(f"`{_cell(s)}`" for s in rep.later_steps[:4]) + (", ..." if len(rep.later_steps) > 4 else "")
        parts.append(f"{rep.later_failed} later step(s) also failed (likely consequences)" + (f": {shown}" if shown else ""))
    parts.append(_cell(rep.cause))
    return " · ".join(parts)


def _render_findings(findings):
    out = []
    for finding in findings:
        out.append(f"**{finding.kind}: {_cell(finding.title)}**")
        if finding.evidence:
            out += ["", _fence(finding.evidence)]
        if finding.hint:
            out += ["", f"_Next step:_ {finding.hint}"]
        out.append("")
    return out


# --------------------------------------------------------------------------- data sources

def _gh(args):
    proc = subprocess.run(["gh", *args], capture_output=True, check=False, timeout=180)
    if proc.returncode != 0:
        raise RuntimeError(proc.stderr.decode("utf-8", "replace").strip()[:300])
    return proc.stdout.decode("utf-8", "replace")


def _json_stream(text):
    decoder, pos, items = json.JSONDecoder(), 0, []
    while pos < len(text):
        while pos < len(text) and text[pos].isspace():
            pos += 1
        if pos >= len(text):
            break
        obj, pos = decoder.raw_decode(text, pos)
        items.append(obj)
    return items


class GhSource:
    def __init__(self, repo, run_id):
        self.repo, self.run_id = repo, run_id

    def jobs(self):
        out = _gh(["api", "--paginate", f"repos/{self.repo}/actions/runs/{self.run_id}/jobs?per_page=100",
                   "--jq", ".jobs[]"])
        return _json_stream(out)

    def log(self, job_id):
        endpoint = f"repos/{self.repo}/actions/jobs/{job_id}/logs"
        error = None
        # Job logs contain ANSI escapes, which newer gh refuses to print without this flag.
        for args in (["api", "--allow-escape-sequences", endpoint], ["api", endpoint]):
            try:
                return _gh(args)
            except RuntimeError as exc:
                error = exc
                if "unknown flag" not in str(exc):
                    break
        print(f"warning: cannot read log of job {job_id}: {error}", file=sys.stderr)
        return ""


class DirSource:
    """Offline source: <dir>/jobs.json and <dir>/logs/<job id>.log."""

    def __init__(self, path):
        self.path = path

    def jobs(self):
        with open(os.path.join(self.path, "jobs.json"), encoding="utf-8") as handle:
            return json.load(handle)

    def log(self, job_id):
        path = os.path.join(self.path, "logs", f"{job_id}.log")
        if not os.path.isfile(path):
            return ""
        with open(path, encoding="utf-8", errors="replace") as handle:
            return handle.read()


def post_comment(repo, pr, body_path, update_only):
    jq = f'.[] | select(.user.login == "{BOT_LOGIN}") | select(.body | contains("{MARKER}")) | .id'
    ids = _gh(["api", "--paginate", f"repos/{repo}/issues/{pr}/comments?per_page=100", "--jq", jq]).split()
    if ids:
        _gh(["api", "--method", "PATCH", f"repos/{repo}/issues/comments/{ids[-1]}", "-F", f"body=@{body_path}"])
    elif not update_only:
        _gh(["api", "--method", "POST", f"repos/{repo}/issues/{pr}/comments", "-F", f"body=@{body_path}"])


# --------------------------------------------------------------------------- main

def load_visual(url, index_path):
    """{'url', 'anchors'} of the uploaded visual report; None without a plausible URL or any anchor."""
    if not re.match(r"^https://[^\s()<>\"']+$", url or ""):
        return None
    try:
        with open(index_path, encoding="utf-8") as handle:
            anchors = json.load(handle).get("anchors")
    except (OSError, ValueError, AttributeError, TypeError):
        return None
    if not isinstance(anchors, dict):
        return None
    anchors = {k: v for k, v in anchors.items() if isinstance(v, str) and re.match(r"^visual-\d+$", v)}
    return {"url": url, "anchors": anchors} if anchors else None


def load_history(path):
    """Base-branch summary written by history.py; None when the file is missing or unusable."""
    try:
        with open(path, encoding="utf-8") as handle:
            data = json.load(handle)
    except (OSError, ValueError, TypeError):
        return None
    return data if isinstance(data, dict) else None


def build(source, artifacts_dir):
    jobs = source.jobs()
    failed = [j for j in jobs if j.get("conclusion") in FAILED_CONCLUSIONS and not SELF_JOB_RE.search(j.get("name", ""))]
    derived = [j for j in failed if DERIVED_JOB_RE.search(j.get("name", ""))]
    failed = [j for j in failed if j not in derived]

    functional = collect_functional(artifacts_dir)
    reports = []
    for job in failed:
        lines = step_lines(source.log(job["id"]), failed_step(job))
        reports.append(analyze_job(job, lines, functional))
    return reports, functional, len(derived)


def insert_ai(markdown, ai_markdown):
    """Replace the AI slot of a rendered report with the AI assessment."""
    block = ai_markdown.strip("\n") + "\n"
    start, end = markdown.find(AI_SLOT_START), markdown.find(AI_SLOT_END)
    if start < 0 or end < start:
        return markdown.rstrip("\n") + "\n\n" + block
    return markdown[:start] + block + markdown[end + len(AI_SLOT_END):]


def post_only(args):
    """Publish already built triage-out files (optionally with an AI section) as the sticky PR comment."""
    try:
        with open(os.path.join(args.out_dir, "comment.md"), encoding="utf-8") as handle:
            comment = handle.read()
        with open(os.path.join(args.out_dir, "triage.json"), encoding="utf-8") as handle:
            has_failures = bool(json.load(handle).get("jobs"))
    except (OSError, ValueError) as exc:
        print(f"warning: nothing to post: {exc}", file=sys.stderr)
        return 0
    if args.ai_file and has_failures and os.path.isfile(args.ai_file):
        with open(args.ai_file, encoding="utf-8") as handle:
            ai_markdown = handle.read()
        if ai_markdown.strip():
            comment = insert_ai(comment, ai_markdown)
    final_path = os.path.join(args.out_dir, "comment_final.md")
    with open(final_path, "w", encoding="utf-8") as handle:
        handle.write(comment)
    if args.pr and args.repo:
        try:
            post_comment(args.repo, args.pr, final_path, update_only=not has_failures)
        except RuntimeError as exc:
            print(f"warning: could not post PR comment: {exc}", file=sys.stderr)
    return 0


def _read_out(args):
    """(triage.md, triage.json data, AI markdown) of --out-dir; None when the report is missing."""
    try:
        with open(os.path.join(args.out_dir, "triage.md"), encoding="utf-8") as handle:
            triage_md = handle.read()
        with open(os.path.join(args.out_dir, "triage.json"), encoding="utf-8") as handle:
            data = json.load(handle)
    except (OSError, ValueError) as exc:
        print(f"warning: no report: {exc}", file=sys.stderr)
        return None
    ai_md = ""
    if args.ai_file and os.path.isfile(args.ai_file):
        with open(args.ai_file, encoding="utf-8") as handle:
            ai_md = handle.read()
    return triage_md, data, ai_md


def write_summary(args):
    """Write triage-out/summary.md (the report with the AI assessment on top); nothing when no job failed."""
    loaded = _read_out(args)
    if not loaded or not loaded[1].get("jobs"):
        return 0
    triage_md, _data, ai_md = loaded
    with open(os.path.join(args.out_dir, "summary.md"), "w", encoding="utf-8") as handle:
        handle.write(insert_ai(triage_md, ai_md) if ai_md.strip() else triage_md)
    return 0


def build_annotation(data, ai_md):
    """Workflow command: a one-line annotation, shown in the Annotations block at the top of the run page."""
    jobs = data.get("jobs") or []
    failures = (data.get("functional") or {}).get("failures") or []
    parts = [_plural(len(jobs), "failed job")]
    if failures:
        parts.append(_plural(len(failures), "failed functional test"))
    text = ", ".join(parts) + "."
    match = re.search(r"\*\*Summary:\*\* (.+)", ai_md or "")
    if match:
        text += " AI: " + match[1].strip()
    text += " Details: job summary of 'CI failure triage' on this page."
    text = text.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")
    return f"::warning title=CI failure triage::{text}"


def annotate(args):
    loaded = _read_out(args)
    if loaded and loaded[1].get("jobs"):
        print(build_annotation(loaded[1], loaded[2]))
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY", ""))
    parser.add_argument("--run-id", default=os.environ.get("GITHUB_RUN_ID", ""))
    parser.add_argument("--sha", default="")
    parser.add_argument("--artifacts-dir", default="")
    parser.add_argument("--out-dir", default="triage-out")
    parser.add_argument("--source-dir", default="", help="read jobs.json/logs/ from a directory instead of the API")
    parser.add_argument("--pr", default="", help="PR number: post/update the sticky comment")
    parser.add_argument("--post-only", action="store_true", help="skip the analysis, post the files in --out-dir")
    parser.add_argument("--ai-file", default="", help="AI assessment markdown for --post-only or --summary")
    parser.add_argument("--summary", action="store_true", help="skip the analysis, write triage-out/summary.md")
    parser.add_argument("--annotate", action="store_true", help="skip the analysis, print a ::warning annotation")
    parser.add_argument("--history", default="", help="base-branch history JSON written by history.py")
    parser.add_argument("--visual-url", default="", help="URL of the uploaded visual_report.html")
    parser.add_argument("--visual-index", default="", help="index JSON written by visual_report.py")
    args = parser.parse_args(argv)

    if args.pr and not args.pr.isdigit():
        parser.error("--pr must be a number")

    if args.summary:
        return write_summary(args)
    if args.annotate:
        return annotate(args)
    server = os.environ.get("GITHUB_SERVER_URL", "https://github.com")
    run_url = f"{server}/{args.repo}/actions/runs/{args.run_id}" if args.repo and args.run_id else ""
    if args.post_only:
        return post_only(args)
    info = {"run_id": args.run_id, "run_url": run_url, "sha": args.sha}

    source = DirSource(args.source_dir) if args.source_dir else GhSource(args.repo, args.run_id)
    reports, functional, omitted = build(source, args.artifacts_dir)
    summary = load_history(args.history)
    apply_history(reports, functional, summary)
    visual = load_visual(args.visual_url, args.visual_index)

    os.makedirs(args.out_dir, exist_ok=True)
    markdown = render(reports, functional, info, omitted, visual)
    if reports:
        comment = render_comment(reports, functional, info, omitted, visual)
    else:
        comment = (f"{MARKER}\n## \u2705 CI failure triage\n\nNo failed jobs in the latest run"
                   + (f" ([run {args.run_id}]({run_url}))" if run_url else "") + ". Earlier failures are resolved.\n")
    outputs = {"triage.md": markdown, "comment.md": comment}
    for name, content in outputs.items():
        with open(os.path.join(args.out_dir, name), "w", encoding="utf-8") as handle:
            handle.write(content)
    with open(os.path.join(args.out_dir, "triage.json"), "w", encoding="utf-8") as handle:
        json.dump({"run": info, "omitted_derived_jobs": omitted, "main_history": summary, "jobs": [asdict(r) for r in reports],
                   "functional": {"platforms": sorted(functional.platforms), "flaky": functional.flaky,
                                  "failures": [asdict(f) for f in functional.failures]}}, handle, indent=2)

    print(f"triage: {len(reports)} failed job(s), {len(functional.failures)} failed functional test(s)")
    if args.pr and args.repo:
        try:
            post_comment(args.repo, args.pr, os.path.join(args.out_dir, "comment.md"), update_only=not reports)
        except RuntimeError as exc:
            print(f"warning: could not post PR comment: {exc}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
