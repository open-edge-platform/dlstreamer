# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
"""Run: python -m unittest discover -s .github/actions/common/ci-failure-triage/tests"""
import base64
import io
import json
import os
import sys
import tempfile
import unittest

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))

import triage  # noqa: E402  pylint: disable=wrong-import-position,import-error
import visual_report  # noqa: E402  pylint: disable=wrong-import-position,import-error

# pylint: disable=protected-access
def sample_image(fmt):
    with io.BytesIO() as buffer:
        Image.new("RGB", (16, 9), "red").save(buffer, format=fmt, quality=90)
        return buffer.getvalue()


PNG = sample_image("PNG")
JPEG = sample_image("JPEG")
GT = {"verdict": "cosmetic", "details": "195/389 frames differ", "text": "t"}


def failure(test="yolo11s_CPU", label="ARL", mode="on_host", os_name="ubuntu24", gt=GT):
    return triage.FailedTest(test, label, mode, os_name, "1s", gt)


def make_report(root, test, platform, stamps, extra_entries=()):
    directory = os.path.join(root, visual_report.REPORTS_ARTIFACT, test, platform)
    os.makedirs(os.path.join(directory, "frames"))
    entries = list(extra_entries) + [
        {"timestamp": stamp, "severity": 10 - i, "unmatched_gt": 1, "unmatched_pred": 0,
         "pairs": [{"label": "person", "gt_prob": 0.9, "pred_prob": 0.4, "iou": 0.55 + i / 100}]}
        for i, stamp in enumerate(stamps)]
    with open(os.path.join(directory, "summary.json"), "w", encoding="utf-8") as handle:
        json.dump(entries, handle)
    for stamp in stamps:
        with open(os.path.join(directory, "frames", f"frame_{stamp}.png"), "wb") as handle:
            handle.write(PNG)


class BuildTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = self.tmp.name

    def tearDown(self):
        self.tmp.cleanup()

    def functional(self, *failures):
        result = triage.Functional()
        result.failures = list(failures)
        return result

    def test_same_result_on_two_platforms_is_one_section_with_both_anchors(self):
        make_report(self.root, "yolo11s_CPU", "ARL_on_host_ubuntu24", [1_000_000_000, 2_000_000_000])
        functional = self.functional(failure(), failure(label="PTL", os_name="ubuntu26"))
        page, anchors = visual_report.build(functional, self.root)
        self.assertEqual(page.count("<section"), 1)
        self.assertEqual(anchors, {"yolo11s_CPU|ARL_on_host": "visual-1", "yolo11s_CPU|PTL_on_host": "visual-1"})
        self.assertEqual(page.count("data:image/jpeg;base64," + base64.b64encode(JPEG).decode("ascii")), 2)
        self.assertIn("ARL_on_host_ubuntu24, PTL_on_host_ubuntu26", page)
        self.assertIn("COSMETIC", page)

    def test_second_platform_is_used_when_the_first_has_no_frames(self):
        make_report(self.root, "yolo11s_CPU", "ARL_on_host_ubuntu24", [1])
        directory = os.path.join(self.root, visual_report.REPORTS_ARTIFACT, "yolo11s_CPU")
        with open(os.path.join(directory, "ARL_on_host_ubuntu24", "frames", "frame_1.png"), "wb") as handle:
            handle.write(b"invalid PNG")
        make_report(self.root, "yolo11s_CPU", "PTL_on_host_ubuntu26", [5])
        functional = self.functional(failure(), failure(label="PTL", os_name="ubuntu26"))
        page, _anchors = visual_report.build(functional, self.root)
        self.assertEqual(page.count("data:image/jpeg;base64,"), 1)
        with open(os.path.join(directory, "PTL_on_host_ubuntu26", "frames", "frame_5.png"), "rb") as handle:
            self.assertEqual(handle.read(), PNG)

    def test_frames_are_capped_and_worst_first(self):
        make_report(self.root, "yolo11s_CPU", "ARL_on_host_ubuntu24", list(range(1, 11)))
        page, _anchors = visual_report.build(self.functional(failure()), self.root)
        self.assertEqual(page.count("<img"), 5)
        self.assertLess(page.index("frame at 0.000 s"), page.index("severity 7.00"))

    def test_twenty_sections_with_five_frames_each(self):
        names = [f"test_{index:02}" for index in range(21)]
        for name in names:
            make_report(self.root, name, "ARL_on_host_ubuntu24", range(6))
        page, anchors = visual_report.build(self.functional(*(failure(name) for name in names)), self.root)
        self.assertEqual(len(anchors), 20)
        self.assertEqual(page.count("<img"), 100)
        self.assertNotIn("test_20", page)

    def test_tests_without_frames_or_in_docker_mode_are_left_out(self):
        make_report(self.root, "has_frames", "ARL_on_host_ubuntu24", [1])
        functional = self.functional(failure("has_frames"), failure("no_report"), failure("docker_test", mode="docker"))
        page, anchors = visual_report.build(functional, self.root)
        self.assertEqual(list(anchors), ["has_frames|ARL_on_host"])
        self.assertNotIn("no_report", page)
        self.assertIsNone(visual_report.build(self.functional(failure("no_report")), self.root))

    def test_hostile_names_and_timestamps_are_handled(self):
        name = "a&b'c"
        make_report(self.root, name, "ARL_on_host_ubuntu24", [1],
                    extra_entries=[{"timestamp": "../../x"}, {"timestamp": True}, {"timestamp": None}, "junk"])
        page, _anchors = visual_report.build(self.functional(failure(name)), self.root)
        self.assertIn("a&amp;b&#x27;c", page)
        self.assertNotIn("a&b", page)
        self.assertEqual(page.count("<img"), 1)

    def test_budget_is_shared_without_linking_empty_sections(self):
        names = ("first", "second", "third")
        for name in names:
            make_report(self.root, name, "ARL_on_host_ubuntu24", [1, 2, 3, 4])
        functional = self.functional(*(failure(name) for name in names))
        original = visual_report.MAX_TOTAL_BYTES
        self.addCleanup(setattr, visual_report, "MAX_TOTAL_BYTES", original)
        for capacity, expected in ((8, [3, 3, 2]), (2, [1, 1])):
            with self.subTest(capacity=capacity):
                visual_report.MAX_TOTAL_BYTES = len(JPEG) * capacity
                page, anchors = visual_report.build(functional, self.root)
                self.assertEqual([part.count("<img") for part in page.split("<section ")[1:]], expected)
                self.assertEqual(list(anchors), [f"{name}|ARL_on_host" for name in names[:len(expected)]])

    def test_total_size_budget_is_respected(self):
        make_report(self.root, "yolo11s_CPU", "ARL_on_host_ubuntu24", [1, 2, 3])
        original = visual_report.MAX_TOTAL_BYTES
        visual_report.MAX_TOTAL_BYTES = len(JPEG) * 2
        try:
            page, _anchors = visual_report.build(self.functional(failure()), self.root)
        finally:
            visual_report.MAX_TOTAL_BYTES = original
        self.assertEqual(page.count("<img"), 2)

    def test_caption(self):
        text = visual_report.caption({"timestamp": 1_500_000_000, "severity": 3.456, "unmatched_gt": 2,
                                      "pairs": [{"label": "car", "iou": 0.5, "gt_prob": 0.9, "pred_prob": -1}]})
        self.assertEqual(text, "frame at 1.500 s · severity 3.46 · 2 missed · car: IoU 0.50, confidence GT 0.90 / test -")

    def test_main_writes_the_page_and_the_index_only_when_there_are_frames(self):
        make_report(self.root, "yolo11s_CPU", "ARL_on_host_ubuntu24", [1])
        original = triage.collect_functional
        triage.collect_functional = lambda _dir: self.functional(failure())
        try:
            out, index = os.path.join(self.root, "v", "visual_report.html"), os.path.join(self.root, "v", "visual.json")
            self.assertEqual(visual_report.main(["--artifacts-dir", self.root, "--out", out, "--index", index]), 0)
            with open(index, encoding="utf-8") as handle:
                self.assertEqual(json.load(handle), {"anchors": {"yolo11s_CPU|ARL_on_host": "visual-1"}})
            triage.collect_functional = lambda _dir: self.functional()
            os.remove(out)
            self.assertEqual(visual_report.main(["--artifacts-dir", self.root, "--out", out, "--index", index]), 0)
            self.assertFalse(os.path.exists(out))
        finally:
            triage.collect_functional = original


class TriageLinksTest(unittest.TestCase):
    URL = "https://github.com/o/r/actions/runs/1/artifacts/5"
    VISUAL = {"url": URL, "anchors": {"yolo11s_CPU|ARL_on_host": "visual-1", "yolo11s_CPU|PTL_on_host": "visual-1"}}

    def functional(self):
        result = triage.Functional(platforms={"ARL_on_host_ubuntu24", "PTL_on_host_ubuntu26"})
        result.failures = [failure(), failure(label="PTL", os_name="ubuntu26"), failure("no_frames_test")]
        return result

    def rows(self, visual):
        return [line for line in triage._functional_section(self.functional(), visual) if line.startswith("| ")]

    def test_frames_column_links_each_platform_to_its_section(self):
        rows = self.rows(self.VISUAL)
        self.assertIn("| Test | Platforms | GT verdict | Details | Scope | Frames |", rows[0])
        merged = next(r for r in rows if "`yolo11s_CPU`" in r)
        self.assertTrue(merged.endswith(f"[ARL]({self.URL}#visual-1) [PTL]({self.URL}#visual-1) |"))
        self.assertTrue(next(r for r in rows if "no_frames_test" in r).endswith("| - |"))

    def test_no_visual_report_means_no_column(self):
        rows = self.rows(None)
        self.assertNotIn("Frames", rows[0])
        self.assertTrue(all(r.count("|") == rows[0].count("|") for r in rows))

    def test_comment_has_one_link_to_the_report(self):
        reports, _functional, _omitted = triage.build(triage.DirSource(os.path.join(HERE, "fixtures", "demo_run")),
                                                      os.path.join(HERE, "fixtures", "demo_run", "artifacts"))
        comment = triage.render_comment(reports, self.functional(), {"run_id": "9"}, 0, self.VISUAL)
        self.assertEqual(comment.count(f"[visual report]({self.URL})"), 1)
        self.assertNotIn("visual report", triage.render_comment(reports, self.functional(), {"run_id": "9"}, 0))

    def test_load_visual_only_accepts_https_urls_and_known_anchors(self):
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "v.json")
            with open(path, "w", encoding="utf-8") as handle:
                json.dump({"anchors": {"a|b": "visual-2", "c|d": "x\"><script>", "e|f": 5}}, handle)
            self.assertEqual(triage.load_visual(self.URL, path), {"url": self.URL, "anchors": {"a|b": "visual-2"}})
            self.assertIsNone(triage.load_visual("", path))
            self.assertIsNone(triage.load_visual("javascript:alert(1)", path))
            self.assertIsNone(triage.load_visual("https://x/y) [evil](z", path))
            self.assertIsNone(triage.load_visual(self.URL, os.path.join(directory, "missing.json")))
            with open(path, "w", encoding="utf-8") as handle:
                handle.write("[1]")
            self.assertIsNone(triage.load_visual(self.URL, path))


if __name__ == "__main__":
    unittest.main()
