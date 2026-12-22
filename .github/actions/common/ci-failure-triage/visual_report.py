# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
"""One self-contained HTML file with the worst frames of the failed functional tests.

It is built from the diff reports (summary.json and frames/*.png) that the functional test jobs already
produce, so a failure can be looked at after opening one small file instead of the whole diff report artifact.
Frames show the groundtruth (green) and the test output (red) boxes.
"""
from __future__ import annotations

import argparse
import base64
import html
import io
import json
import os
import sys

from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import triage  # noqa: E402  pylint: disable=wrong-import-position,import-error

# pylint: disable=protected-access
REPORTS_ARTIFACT = "DIFF_REPORTS_DLS_functional_tests"
JPEG_QUALITY = 90
MAX_FRAMES_PER_TEST = 5
MAX_SECTIONS = 20
MAX_PAIRS_PER_FRAME = 3
MAX_TOTAL_BYTES = 50 * 1024 * 1024
MAX_FRAME_BYTES = 4 * 1024 * 1024

BADGE_COLORS = {"cosmetic": "#2e7d32", "borderline": "#f9a825", "significant": "#c62828", "no-output": "#6a1b9a",
                "pipeline-error": "#6a1b9a", "framework-error": "#6a1b9a", "no-diff": "#757575"}
STYLE = """\
body{font-family:Segoe UI,Arial,sans-serif;margin:24px;max-width:1200px;color:#222}
h1{font-size:22px}h2{font-size:18px;margin-top:32px;border-top:1px solid #ddd;padding-top:16px}
.badge{color:#fff;border-radius:4px;padding:2px 8px;font-size:13px;margin-left:8px}
.frame{margin:16px 0}.frame img{max-width:100%;border:1px solid #ccc}.cap{font-size:13px;color:#444}
.legend b.gt{color:#009600}.legend b.pred{color:#e60000}
"""


def frame_entries(directory):
    """(summary entry, png path) of the most divergent frames that have a rendered image."""
    try:
        with open(os.path.join(directory, "summary.json"), encoding="utf-8") as handle:
            summary = json.load(handle)
    except (OSError, ValueError):
        return []
    out = []
    for entry in summary if isinstance(summary, list) else []:
        stamp = entry.get("timestamp") if isinstance(entry, dict) else None
        if not isinstance(stamp, int) or isinstance(stamp, bool):
            continue
        path = os.path.join(directory, "frames", f"frame_{stamp}.png")
        if os.path.isfile(path):
            out.append((entry, path))
        if len(out) == MAX_FRAMES_PER_TEST:
            break
    return out


def _number(value, digits=2):
    return f"{value:.{digits}f}" if isinstance(value, (int, float)) and not isinstance(value, bool) and value >= 0 else "-"


def caption(entry):
    parts = [f"frame at {entry['timestamp'] / 1e9:.3f} s", f"severity {_number(entry.get('severity'))}"]
    if entry.get("unmatched_gt"):
        parts.append(f"{entry['unmatched_gt']} missed")
    if entry.get("unmatched_pred"):
        parts.append(f"{entry['unmatched_pred']} extra")
    pairs = [p for p in entry.get("pairs") or [] if isinstance(p, dict) and isinstance(p.get("iou"), (int, float))]
    for pair in sorted(pairs, key=lambda p: p["iou"])[:MAX_PAIRS_PER_FRAME]:
        parts.append(f"{pair.get('label', '?')}: IoU {_number(pair['iou'])}, confidence GT "
                     f"{_number(pair.get('gt_prob'))} / test {_number(pair.get('pred_prob'))}")
    return " · ".join(parts)


def _take_frame(candidates, selected, remaining):
    if not remaining:
        return 0
    for entry, path in candidates:
        try:
            with Image.open(path, formats=["PNG"]) as image, io.BytesIO() as buffer:
                image.convert("RGB").save(buffer, format="JPEG", quality=JPEG_QUALITY)
                jpeg = buffer.getvalue()
        except (OSError, ValueError, Image.DecompressionBombError):
            continue
        if len(jpeg) <= min(MAX_FRAME_BYTES, remaining):
            selected.append((entry, jpeg))
            return len(jpeg)
    return 0


def select_frames(ordered, artifacts_dir):
    """Give each group a turn before spending the remaining JPEG budget on extra frames."""
    groups = []
    remaining = MAX_TOTAL_BYTES
    for members in ordered:
        for member in sorted(members, key=lambda item: item.platform):
            directory = os.path.join(artifacts_dir, REPORTS_ARTIFACT, member.test, member.platform)
            candidates = iter(frame_entries(directory))
            selected = []
            remaining -= _take_frame(candidates, selected, remaining)
            if selected:
                groups.append((members, candidates, selected))
                break
        if len(groups) == MAX_SECTIONS or not remaining:
            break
    for _ in range(MAX_FRAMES_PER_TEST - 1):
        for _, candidates, selected in groups:
            remaining -= _take_frame(candidates, selected, remaining)
    return [(members, selected) for members, _, selected in groups]


def section(anchor, members, frames):
    first = members[0]
    verdict = (first.gt or {}).get("verdict", "none")
    color = BADGE_COLORS.get(verdict, "#757575")
    platforms = ", ".join(sorted({m.platform for m in members}))
    out = [f'<section id="{anchor}">',
           f'<h2>{html.escape(first.test)}<span class="badge" style="background:{color}">'
           f'{html.escape(verdict.upper())}</span></h2>',
           f"<p>Platforms: {html.escape(platforms)}</p>",
           f"<p>{html.escape((first.gt or {}).get('details', ''))}</p>"]
    for entry, jpeg in frames:
        data = base64.b64encode(jpeg).decode("ascii")
        out.append(f'<div class="frame"><img alt="frame" src="data:image/jpeg;base64,{data}">'
                   f'<div class="cap">{html.escape(caption(entry))}</div></div>')
    out.append("</section>")
    return "\n".join(out)


def build(functional, artifacts_dir):
    """(html, {'test|label_mode': anchor}) for the failed tests that have rendered frames; None without any."""
    groups = {}
    for failure in functional.failures:
        if failure.mode == "on_host":
            groups.setdefault(triage.failure_group_key(failure.test, failure.mode, failure.gt), []).append(failure)
    ordered = sorted(groups.values(), key=lambda g: (triage._verdict_rank(g[0]), g[0].test, g[0].platform))

    sections, toc, anchors = [], [], {}
    for members, frames in select_frames(ordered, artifacts_dir):
        anchor = f"visual-{len(sections) + 1}"
        sections.append(section(anchor, members, frames))
        toc.append(f'<li><a href="#{anchor}">{html.escape(members[0].test)}</a> '
                   f'({html.escape(", ".join(sorted({m.platform for m in members})))})</li>')
        for member in members:
            anchors[f"{member.test}|{member.label}_{member.mode}"] = anchor
    if not sections:
        return None
    page = ("<!doctype html><html><head><meta charset=\"utf-8\"><title>Functional test failures - frames</title>"
            f"<style>{STYLE}</style></head><body>\n<h1>Functional test failures: most divergent frames</h1>\n"
            '<p class="legend"><b class="gt">Green</b> boxes are the groundtruth, <b class="pred">red</b> boxes are the '
            "test output. Only the worst frames are shown; the complete diff reports and the groundtruth update "
            f"proposals are in the artifact <code>{REPORTS_ARTIFACT}</code>.</p>\n<ul>{''.join(toc)}</ul>\n"
            + "\n".join(sections) + "\n</body></html>\n")
    return page, anchors


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--artifacts-dir", required=True)
    parser.add_argument("--out", required=True)
    parser.add_argument("--index", required=True)
    args = parser.parse_args(argv)

    functional = triage.collect_functional(args.artifacts_dir)
    built = build(functional, args.artifacts_dir)
    if built is None:
        print("visual report: no failed test has rendered frames")
        return 0
    page, anchors = built
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "w", encoding="utf-8") as handle:
        handle.write(page)
    with open(args.index, "w", encoding="utf-8") as handle:
        json.dump({"anchors": anchors}, handle, indent=2)
    print(f"visual report: {len(set(anchors.values()))} test(s), {os.path.getsize(args.out) // 1024} KiB")
    return 0


if __name__ == "__main__":
    sys.exit(main())
