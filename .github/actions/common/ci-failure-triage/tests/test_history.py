# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
"""Run: python -m unittest discover -s .github/actions/common/ci-failure-triage/tests"""
import json
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))

import ai_assess  # noqa: E402  pylint: disable=wrong-import-position,import-error
import history  # noqa: E402  pylint: disable=wrong-import-position,import-error
import triage  # noqa: E402  pylint: disable=wrong-import-position,import-error

# pylint: disable=protected-access
DEMO = os.path.join(HERE, "fixtures", "demo_run")
JOB_PYLINT = "DLS SCAN: pylint"
PLATFORM_JOB = "DLS BUILD & TEST: .deb pkgs & img / [ARL] Build and test ubuntu24 .debs & deb imgs"
TEST_KEY = "detection_yolo11s_CPU|ARL_on_host"


def run(run_id, jobs=(), tests=(), flaky=()):
    return {"id": run_id, "sha": "a" * 40, "failed_jobs": list(jobs), "failed_tests": list(tests), "flaky": list(flaky)}


class SummarizeTest(unittest.TestCase):
    def test_counts_runs_and_remembers_the_latest(self):
        summary = history.summarize({"branch": "main", "runs": [
            run(3, [JOB_PYLINT], [TEST_KEY], ["t_flaky"]),
            run(2, [JOB_PYLINT]),
            run(1, [], [TEST_KEY], ["t_flaky"])]})
        self.assertEqual(summary["runs"], 3)
        self.assertEqual(summary["jobs"], {JOB_PYLINT: 2})
        self.assertEqual(summary["tests"], {TEST_KEY: 2})
        self.assertEqual(summary["flaky"], {"t_flaky": 2})
        self.assertEqual(summary["latest_failed_jobs"], [JOB_PYLINT])

    def test_no_runs(self):
        summary = history.summarize({"runs": []})
        self.assertEqual((summary["runs"], summary["latest_failed_tests"]), (0, []))


class CollectTest(unittest.TestCase):
    def setUp(self):
        self.calls = []
        self.original_gh, self.original_tests = triage._gh, history.failed_tests
        triage._gh = self.fake
        history.failed_tests = lambda repo, run_id: ([TEST_KEY], ["t_flaky"])

    def tearDown(self):
        triage._gh, history.failed_tests = self.original_gh, self.original_tests

    def fake(self, args):
        endpoint = next(a for a in args if a.startswith("repos/"))
        self.calls.append(endpoint)
        if "/workflows/" in endpoint:
            return "\n".join(json.dumps({"id": i, "head_sha": "b" * 40}) for i in (30, 20, 10))
        if "/runs/20/" in endpoint:
            return json.dumps({"name": PLATFORM_JOB})
        if "/runs/30/" in endpoint:
            return json.dumps({"name": "DLS TEST: Optimizer / [ARL] Build and test ubuntu24 .debs & deb imgs"})
        return json.dumps({"name": JOB_PYLINT}) if "/runs/10/" in endpoint else ""

    def test_current_run_is_excluded_and_tests_are_read_only_for_platform_failures(self):
        result = history.collect("o/r", "wf.yaml", "main", exclude_run="30", limit=5)
        self.assertEqual([r["id"] for r in result["runs"]], [20, 10])
        self.assertEqual(result["runs"][0]["failed_tests"], [TEST_KEY])
        self.assertEqual(result["runs"][1]["failed_jobs"], [JOB_PYLINT])
        self.assertEqual(result["runs"][1]["failed_tests"], [])

    def test_optimizer_failure_does_not_load_deb_results(self):
        run = history.collect("o/r", "wf.yaml", "main", exclude_run="", limit=1)["runs"][0]
        self.assertIn("Optimizer", run["failed_jobs"][0])
        self.assertEqual(run["failed_tests"], [])
        self.assertEqual(run["flaky"], [])

    def test_limit_and_branch_are_applied(self):
        result = history.collect("o/r", "wf.yaml", "release/1", exclude_run="", limit=1)
        self.assertEqual(len(result["runs"]), 1)
        self.assertIn("branch=release%2F1", self.calls[0])

    def test_api_failure_writes_nothing(self):
        def broken(_args):
            raise RuntimeError("HTTP 403")

        triage._gh = broken
        with tempfile.TemporaryDirectory() as directory:
            out = os.path.join(directory, "h.json")
            self.assertEqual(history.main(["--repo", "o/r", "--out", out]), 0)
            self.assertFalse(os.path.exists(out))


class ApplyHistoryTest(unittest.TestCase):
    SUMMARY = {"runs": 5, "jobs": {}, "tests": {}, "flaky": {}, "latest_failed_jobs": [], "latest_failed_tests": []}

    @classmethod
    def setUpClass(cls):
        cls.base_reports, cls.base_functional, cls.omitted = triage.build(
            triage.DirSource(DEMO), os.path.join(DEMO, "artifacts"))

    def fresh(self):
        reports, functional, _ = triage.build(triage.DirSource(DEMO), os.path.join(DEMO, "artifacts"))
        return reports, functional

    def test_text(self):
        self.assertEqual(triage.history_text({}), "")
        self.assertEqual(triage.history_text({"failed": 0, "runs": 5}), "not failing on main (last 5 runs)")
        self.assertEqual(triage.history_text({"failed": 3, "runs": 5, "latest": True, "flaky": 2}),
                         "also failing on main: 3 of the last 5 runs (latest too), flaky in 2")
        self.assertIn("latest passed", triage.history_text({"failed": 1, "runs": 5, "latest": False}))

    def test_history_is_attached_to_jobs_and_tests_and_rendered(self):
        reports, functional = self.fresh()
        pylint_job = next(r for r in reports if JOB_PYLINT in r.name)
        first = functional.failures[0]
        summary = dict(self.SUMMARY, jobs={pylint_job.name: 4},
                       tests={f"{first.test}|{first.label}_{first.mode}": 2},
                       latest_failed_jobs=[pylint_job.name], flaky={first.test: 1})
        triage.apply_history(reports, functional, summary)
        self.assertEqual(pylint_job.main_history, {"failed": 4, "runs": 5, "latest": True})
        self.assertEqual(first.main_history["failed"], 2)
        markdown = triage.render(reports, functional, {"run_id": "9"}, 0)
        self.assertIn("also failing on main: 4 of the last 5 runs (latest too)", markdown)
        self.assertIn("also failing on main: 2 of the last 5 runs", markdown)
        self.assertIn("not failing on main (last 5 runs)", markdown)

    def test_no_history_changes_nothing(self):
        reports, functional = self.fresh()
        triage.apply_history(reports, functional, None)
        triage.apply_history(reports, functional, dict(self.SUMMARY, runs=0))
        self.assertTrue(all(r.main_history == {} for r in reports))
        self.assertNotIn("on main", triage.render(reports, functional, {"run_id": "9"}, 0))

    def test_ai_context_carries_the_history(self):
        reports, functional = self.fresh()
        summary = dict(self.SUMMARY, jobs={r.name: 5 for r in reports}, tests={
            f"{f.test}|{f.label}_{f.mode}": 3 for f in functional.failures})
        triage.apply_history(reports, functional, summary)
        with tempfile.TemporaryDirectory() as directory:
            code = triage.main(["--source-dir", DEMO, "--artifacts-dir", os.path.join(DEMO, "artifacts"),
                                "--out-dir", directory, "--repo", "o/r", "--run-id", "9",
                                "--history", os.path.join(directory, "h.json")])
            self.assertEqual(code, 0)
            with open(os.path.join(directory, "h.json"), "w", encoding="utf-8") as handle:
                json.dump(summary, handle)
            triage.main(["--source-dir", DEMO, "--artifacts-dir", os.path.join(DEMO, "artifacts"),
                         "--out-dir", directory, "--repo", "o/r", "--run-id", "9",
                         "--history", os.path.join(directory, "h.json")])
            data, loaded = ai_assess.load_triage(os.path.join(directory, "triage.json"))
        context, _labels = ai_assess.build_context(data, loaded)
        self.assertTrue(all("main_history" in g for g in context["groups"]))
        self.assertTrue(all("main_history" in t for t in context["tests"]))
        self.assertEqual(data["main_history"]["runs"], 5)
        self.assertIn("main_history", ai_assess.PROMPT_INSTRUCTIONS)

    def test_unusable_history_file_is_ignored(self):
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "h.json")
            with open(path, "w", encoding="utf-8") as handle:
                handle.write("[1, 2")
            self.assertIsNone(triage.load_history(path))
            self.assertIsNone(triage.load_history(os.path.join(directory, "missing.json")))
            self.assertIsNone(triage.load_history(""))


if __name__ == "__main__":
    unittest.main()
