# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
"""Run: python -m unittest discover -s .github/actions/common/ci-failure-digest/tests"""
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))

import digest  # noqa: E402  pylint: disable=wrong-import-position,import-error

DEMO = os.path.join(HERE, "fixtures", "demo_run")


class DemoRunTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.reports, cls.functional, cls.omitted = digest.build(
            digest.DirSource(DEMO), os.path.join(DEMO, "artifacts"))
        cls.by_name = {r.name: r for r in cls.reports}

    def job(self, fragment):
        matches = [r for r in self.reports if fragment in r.name]
        self.assertEqual(len(matches), 1, fragment)
        return matches[0]

    def titles(self, fragment):
        return [f.title for f in self.job(fragment).findings]

    def test_derived_and_successful_jobs_are_omitted(self):
        self.assertEqual(self.omitted, 1)
        self.assertEqual(len(self.reports), 9)
        self.assertNotIn("DLS SCAN: Bandit", self.by_name)

    def test_pylint_errors_only(self):
        finding = self.job("DLS SCAN: pylint").findings[0]
        self.assertEqual(finding.title, "pylint: 2 error/fatal message(s)")
        self.assertIn("tests/ci_failure_demo/demo_pylint.py:9:11: E0602: Undefined variable 'missing_value' "
                      "(undefined-variable)", finding.evidence)

    def test_shellcheck_orders_errors_first(self):
        finding = self.job("DLS SCAN: shellcheck").findings[0]
        self.assertEqual(finding.title, "shellcheck: 1 error, 1 info")
        self.assertTrue(finding.evidence[0].startswith("tests/ci_failure_demo/demo_shellcheck.sh:7 SC2115 (error)"))

    def test_yamllint_and_license(self):
        self.assertEqual(self.titles("DLS SCAN: yamllint"), ["yamllint: 1 error(s), 1 warning(s)"])
        license_finding = self.job("check license headers").findings[0]
        self.assertEqual(license_finding.title, "License header check: 2 problem(s)")
        self.assertIn("tests/ci_failure_demo/demo_shellcheck.sh: Year 2026 is missing", license_finding.evidence)

    def test_compile_error_is_first_finding(self):
        findings = self.job("make build").findings
        self.assertEqual(findings[0].title, "Compilation failed: 2 distinct error(s)")
        self.assertIn("gvadetect.cpp:128:17: error", findings[0].evidence[0])
        self.assertTrue(any("Build tool reported failure" in f.title for f in findings))

    def test_unit_test_failure(self):
        finding = self.job("run unit tests").findings[0]
        self.assertEqual(finding.title, "Unit tests failed: 1")
        self.assertEqual(finding.evidence[0], "VideoFrameTest.AddRegion")

    def test_network_failure_is_infra(self):
        report = self.job("models download /")
        self.assertEqual(report.cause, "Likely infrastructure / flaky - rerun the job")
        self.assertEqual(report.findings[0].kind, "infra")

    def test_functional_failures_get_gt_verdicts(self):
        verdicts = {(f.test, f.label): (f.gt or {}).get("verdict") for f in self.functional.failures}
        self.assertEqual(verdicts[("detection_yolo11s_CPU", "ARL")], "cosmetic")
        self.assertEqual(verdicts[("detection_yolo11s_CPU", "PTL")], "borderline")
        self.assertEqual(verdicts[("classification_resnet_GPU", "ARL")], "significant")
        self.assertIsNone(verdicts[("python_prompted_detection_NPU", "PTL")])
        self.assertEqual(self.functional.flaky, ["python_smart_nvr_CPU (ARL_on_host_ubuntu24)"])

    def test_platform_job_points_to_functional_section(self):
        arl = self.job("[ARL]")
        self.assertEqual(arl.findings[0].title,
                         "2 functional test(s) failed: detection_yolo11s_CPU, classification_resnet_GPU")
        self.assertNotEqual(arl.findings[0].kind, "other")

    def test_plugin_crash_signature_on_ptl(self):
        ptl = self.job("[PTL]")
        crash = [f for f in ptl.findings if "plugin scanner crashed" in f.title]
        self.assertTrue(crash)
        self.assertIn("/opt/intel/dlstreamer/gstreamer/lib/gstreamer-1.0/libgstpython.so", crash[0].evidence)

    def test_render_contains_sections_and_marker(self):
        markdown = digest.render(self.reports, self.functional, {"run_id": "9", "run_url": "u", "sha": "abcdef12345"},
                                 self.omitted)
        self.assertTrue(markdown.startswith(digest.MARKER))
        self.assertIn("### Functional test failures", markdown)
        self.assertIn("**COSMETIC**", markdown)
        self.assertIn("1 derived status-check job(s) omitted", markdown)


class ClassifyGtTest(unittest.TestCase):
    def frame(self, severity=0.0, missed=0, extra=0, pairs=()):
        return {"severity": severity, "unmatched_gt": missed, "unmatched_pred": extra, "pairs": list(pairs)}

    def test_no_diff(self):
        self.assertEqual(digest.classify_gt([self.frame()])["verdict"], "no-diff")

    def test_cosmetic_boundary(self):
        pair = {"label": "a", "gt_prob": 0.9, "pred_prob": 0.86, "iou": 0.9}
        self.assertEqual(digest.classify_gt([self.frame(0.1, pairs=[pair])])["verdict"], "cosmetic")

    def test_confidence_drift_above_threshold_is_not_cosmetic(self):
        pair = {"label": "a", "gt_prob": 0.9, "pred_prob": 0.7, "iou": 0.95}
        self.assertEqual(digest.classify_gt([self.frame(0.2, pairs=[pair])])["verdict"], "borderline")

    def test_many_missing_boxes_are_significant(self):
        frames = [self.frame(1.5, missed=1) for _ in range(10)]
        self.assertEqual(digest.classify_gt(frames)["verdict"], "significant")

    def test_negative_confidence_is_ignored(self):
        pair = {"label": "a", "gt_prob": -1, "pred_prob": 0.9, "iou": 0.99}
        result = digest.classify_gt([self.frame(0.01, pairs=[pair])])
        self.assertEqual(result["verdict"], "cosmetic")
        self.assertIsNone(result["metrics"]["max_conf_delta"])


class RenderingSafetyTest(unittest.TestCase):
    def test_fence_is_longer_than_backticks_in_evidence(self):
        fenced = digest._fence(["a ``` b", "c"])  # pylint: disable=protected-access
        self.assertTrue(fenced.startswith("````\n"))
        self.assertTrue(fenced.endswith("\n````"))

    def test_cell_escapes_table_and_html(self):
        self.assertEqual(digest._cell("a|b <i>`x`"), "a\\|b &lt;i&gt;'x'")  # pylint: disable=protected-access

    def test_cap_cuts_at_section_boundary(self):
        body = digest.MARKER + "\n" + (digest.SECTION + "\n" + "x" * 1000 + "\n") * 100
        capped = digest.cap_for_comment(body, "http://run")
        self.assertLessEqual(len(capped), digest.MAX_COMMENT_CHARS)
        self.assertIn("truncated", capped)

    def test_cap_keeps_short_documents(self):
        self.assertEqual(digest.cap_for_comment("short", ""), "short")

    def test_clean_log_removes_timestamp_and_ansi(self):
        lines = digest.clean_log("2026-12-09T10:00:00.1234567Z \x1b[31mred\x1b[0m\n")
        self.assertEqual(lines, ["red"])


class RealLogRegressionTest(unittest.TestCase):
    def test_package_not_found_after_repository_outage_is_infra(self):
        lines = [
            "Err:54 https://snapshot.ppa.launchpadcontent.net/kobuk-team/intel-graphics/ubuntu/20260916T030400Z noble/main"
            " amd64 va-driver-all amd64 2.24.1-1~24.04~ppa2",
            "  500  Internal Server Error [IP: 185.125.189.37 443]",
            "E: Failed to fetch https://snapshot.ppa.launchpadcontent.net/kobuk-team/intel-graphics/ubuntu/20260916T030400Z/"
            "pool/main/libv/libva/va-driver-all_2.24.1-1%7e24.04%7eppa2_amd64.deb  500  Internal Server Error",
            "E: Unable to locate package intel-dlstreamer",
            "##[error]Process completed with exit code 100.",
        ]
        job = {"name": "DLS TEST: Optimizer / [ARL] Build", "steps": [
            {"name": "Install DL Streamer on-host", "number": 17, "conclusion": "failure"}]}
        report = digest.analyze_job(job, lines, digest.Functional())
        self.assertEqual(report.cause, "Likely infrastructure / flaky - rerun the job")
        self.assertEqual(report.findings[0].kind, "infra")
        self.assertEqual(report.findings[-1].title, "Package not found in the distro repository")

    def test_missing_package_without_outage_is_a_code_problem(self):
        job = {"name": "DLS BUILD: x", "steps": [{"name": "Install", "number": 1, "conclusion": "failure"}]}
        report = digest.analyze_job(job, ["E: Unable to locate package foo"], digest.Functional())
        self.assertEqual(report.cause, "Problem in the change or its tests")

    def test_yamllint_github_format(self):
        lines = ["##[group]./.yamllint", '##[warning]1:1 [document-start] missing document start "---"',
                 "##[endgroup]", "##[group]./tests/demo.yaml",
                 "##[error]3:2 syntax error: expected <block end>, but found '<block mapping start>' (syntax)",
                 "##[endgroup]"]
        finding = digest.scan_yamllint(lines)[0]
        self.assertEqual(finding.title, "yamllint: 1 error(s), 1 warning(s)")
        self.assertTrue(finding.evidence[0].startswith("tests/demo.yaml:3:2 error syntax error"))

    def test_yamllint_lists_only_errors_when_present(self):
        lines = ["##[group]./a.yaml", "##[warning]1:1 [document-start] x", "##[error]3:2 syntax error: y (syntax)"]
        finding = digest.scan_yamllint(lines)[0]
        self.assertEqual(len(finding.evidence), 1)
        self.assertEqual(digest.scan_yamllint(lines[:2])[0].evidence, ["a.yaml:1:1 warning [document-start] x"])

    def test_image_size_evidence_from_step_env(self):
        lines = ["env:", "  CURRENT_IMAGE_SIZE_U24: 5400", "  CURRENT_IMAGE_SIZE_U26: 5000",
                 "  EXPECTED_SIZE_MB_DEV_U24: 5100", "  EXPECTED_SIZE_MB_DEV_U26: 5000", '  THRESHOLD_SIZE_MB: "100"']
        self.assertEqual(digest.size_check_evidence(lines), [
            "U24: current 5400 MB, expected 5100 MB, diff +300 MB, allowed +/-100 MB",
            "U26: current 5000 MB, expected 5000 MB, diff +0 MB, allowed +/-100 MB"])
        job = {"name": "Check DEV Image Size", "steps": [{"name": "Validate", "number": 2, "conclusion": "failure"}]}
        report = digest.analyze_job(job, lines + ["\u274c Docker image size check failed"], digest.Functional())
        self.assertIn("U24: current 5400 MB", report.findings[0].evidence[0])

    def test_image_size_signature_ignores_echoed_script(self):
        job = {"name": "Check DEV Image Size", "steps": [{"name": "Validate", "number": 2, "conclusion": "failure"}]}
        script_only = ['  echo "\u274c Docker image size check failed"', "  exit 1"]
        self.assertEqual(digest.analyze_job(job, script_only, digest.Functional()).cause, "Unknown - see log")
        output = script_only + ["\u274c Docker image size check failed"]
        report = digest.analyze_job(job, output, digest.Functional())
        self.assertEqual(report.cause, "Check against expected values - see next step")


class AptRepositoryFailureTest(unittest.TestCase):
    LOG = "\n".join([
        "#64 27.07   503  Service Unavailable [IP: 185.125.189.36 443]",
        "#64 27.07   404  NOT FOUND [IP: 185.125.189.36 443]",
        "#64 27.47 E: Failed to fetch https://snapshot.ppa.launchpadcontent.net/kobuk-team/intel-graphics/ubuntu/"
        "20260916T030400Z/dists/resolute/main/binary-amd64/Packages  404  NOT FOUND [IP: 185.125.189.36 443]",
        '#64 ERROR: process "/bin/bash -c apt-get update" did not complete successfully: exit code: 100',
        "##[error]Process completed with exit code 1.",
    ])

    def test_repository_outage_is_infra_not_a_code_problem(self):
        job = {"name": "DLS BUILD & TEST: .deb pkgs / [PTL] Build", "html_url": "u",
               "steps": [{"name": "Build", "number": 3, "conclusion": "failure"},
                         {"name": "Install", "number": 4, "conclusion": "failure"},
                         {"name": "Run tests", "number": 5, "conclusion": "failure"}]}
        report = digest.analyze_job(job, digest.clean_log(self.LOG), digest.Functional())
        self.assertEqual(report.cause, "Likely infrastructure / flaky - rerun the job")
        self.assertEqual(report.findings[0].title, "Package repository unavailable: snapshot.ppa.launchpadcontent.net")
        self.assertEqual(report.findings[-1].title, "Docker build step failed")
        self.assertEqual(report.later_failed, 2)

    def test_compile_error_still_wins_over_wrapper_and_infra(self):
        lines = ["/a/b.cpp:1:2: error: boom", "make: *** [all] Error 2", "Could not resolve host: x"]
        job = {"name": "DLS BUILD: make build", "steps": [{"name": "Build", "number": 1, "conclusion": "failure"}]}
        report = digest.analyze_job(job, lines, digest.Functional())
        self.assertEqual(report.cause, "Problem in the change or its tests")
        self.assertTrue(report.findings[0].title.startswith("Compilation failed"))


class GhSourceLogTest(unittest.TestCase):
    def run_log(self, fake_gh):
        original = digest._gh  # pylint: disable=protected-access
        digest._gh = fake_gh  # pylint: disable=protected-access
        try:
            return digest.GhSource("o/r", "1").log(7)
        finally:
            digest._gh = original  # pylint: disable=protected-access

    def test_uses_allow_escape_sequences(self):
        calls = []

        def fake(args):
            calls.append(args)
            return "log text"

        self.assertEqual(self.run_log(fake), "log text")
        self.assertIn("--allow-escape-sequences", calls[0])

    def test_falls_back_for_old_gh(self):
        def fake(args):
            if "--allow-escape-sequences" in args:
                raise RuntimeError("unknown flag: --allow-escape-sequences")
            return "log text"

        self.assertEqual(self.run_log(fake), "log text")

    def test_other_errors_return_empty_log(self):
        def fake(_args):
            raise RuntimeError("HTTP 403")

        self.assertEqual(self.run_log(fake), "")


class MainTest(unittest.TestCase):
    def test_writes_outputs_without_posting(self):
        with tempfile.TemporaryDirectory() as out:
            code = digest.main(["--source-dir", DEMO, "--artifacts-dir", os.path.join(DEMO, "artifacts"),
                                "--out-dir", out, "--repo", "o/r", "--run-id", "9"])
            self.assertEqual(code, 0)
            for name in ("digest.md", "comment.md", "digest.json"):
                self.assertTrue(os.path.getsize(os.path.join(out, name)) > 0)

    def test_rejects_non_numeric_pr(self):
        with self.assertRaises(SystemExit):
            digest.main(["--source-dir", DEMO, "--pr", "1; rm -rf /"])


if __name__ == "__main__":
    unittest.main()
