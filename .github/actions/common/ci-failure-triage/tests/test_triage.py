# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
"""Run: python -m unittest discover -s .github/actions/common/ci-failure-triage/tests"""
import atexit
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))

import triage  # noqa: E402  pylint: disable=wrong-import-position,import-error

def _prepare_demo_run():
    directory = tempfile.TemporaryDirectory()
    atexit.register(directory.cleanup)
    root = Path(directory.name)
    files = json.loads((Path(HERE) / "fixtures" / "demo_run.json").read_bytes())
    for name, content in files.items():
        path = (root / name).resolve()
        path.relative_to(root.resolve())
        path.parent.mkdir(parents=True, exist_ok=True)
        text = json.dumps(content) if path.suffix == ".json" else "\n".join(content)
        path.write_text(text, encoding="utf-8")
    return directory.name


DEMO = _prepare_demo_run()


class DemoRunTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.reports, cls.functional, cls.omitted = triage.build(
            triage.DirSource(DEMO), os.path.join(DEMO, "artifacts"))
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
        self.assertFalse(any("Build tool reported failure" in f.title for f in findings))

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
        markdown = triage.render(self.reports, self.functional, {"run_id": "9", "run_url": "u", "sha": "abcdef12345"},
                                 self.omitted)
        self.assertTrue(markdown.startswith(triage.MARKER))
        self.assertIn("### Functional test failures", markdown)
        self.assertIn("**COSMETIC**", markdown)
        self.assertIn("1 derived status-check job(s) omitted", markdown)

    def test_report_starts_with_counts_and_the_ai_slot(self):
        markdown = triage.render(self.reports, self.functional, {"run_id": "9", "run_url": "u"}, self.omitted)
        self.assertLess(markdown.index("**9 failed jobs:**"), markdown.index(triage.AI_SLOT_START))
        self.assertLess(markdown.index(triage.AI_SLOT_START), markdown.index("### At a glance"))
        self.assertIn("**4 failed functional tests:**", markdown)
        self.assertIn("\U0001F4A5 1 no diff report", markdown)

    def test_worst_functional_failures_come_first(self):
        table = "\n".join(triage._functional_section(self.functional))  # pylint: disable=protected-access
        self.assertLess(table.index("python_prompted_detection_NPU"), table.index("classification_resnet_GPU"))
        self.assertLess(table.index("classification_resnet_GPU"), table.index("detection_yolo11s_CPU"))

    def test_identical_failures_on_several_platforms_share_one_row(self):
        gt = {"verdict": "cosmetic", "details": "195/389 frames differ", "text": "t"}
        functional = triage.Functional(platforms={"ARL_on_host_ubuntu24", "PTL_on_host_ubuntu26"})
        functional.failures = [triage.FailedTest("yolo11s_CPU", "ARL", "on_host", "ubuntu24", "1s", gt),
                               triage.FailedTest("yolo11s_CPU", "PTL", "on_host", "ubuntu26", "1s", gt),
                               triage.FailedTest("yolo11s_CPU", "WCL", "on_host", "ubuntu26", "1s",
                                                 dict(gt, details="other numbers"))]
        rows = [line for line in triage._functional_section(functional) if line.startswith("| `yolo11s")]  # pylint: disable=protected-access
        self.assertEqual(len(rows), 2)
        self.assertTrue(any("ARL_on_host_ubuntu24, PTL_on_host_ubuntu26" in row for row in rows))

    def test_comment_is_short_and_has_no_evidence(self):
        comment = triage.render_comment(self.reports, self.functional, {"run_id": "9", "run_url": "u"}, self.omitted)
        self.assertTrue(comment.startswith(triage.MARKER))
        self.assertIn(triage.AI_SLOT_START, comment)
        self.assertNotIn("<details>", comment)
        self.assertNotIn("```", comment)
        self.assertLess(len(comment), 3000)

    def test_comment_lists_at_most_the_job_limit(self):
        many = [self.reports[0]] * (triage.MAX_COMMENT_JOBS + 3)
        comment = triage.render_comment(many, triage.Functional(), {"run_id": "9"}, 0)
        self.assertIn("...and 3 more", comment)

    def test_helper_jobs_are_not_analysed(self):
        for name in ("CI failure triage", "DLS AUTOFIX: code style & license headers"):
            self.assertTrue(triage.SELF_JOB_RE.search(name), name)
        self.assertFalse(triage.SELF_JOB_RE.search("DLS SCAN: pylint"))


class ClassifyGtTest(unittest.TestCase):
    def frame(self, severity=0.0, missed=0, extra=0, pairs=()):
        return {"severity": severity, "unmatched_gt": missed, "unmatched_pred": extra, "pairs": list(pairs)}

    def test_no_diff(self):
        self.assertEqual(triage.classify_gt([self.frame()])["verdict"], "no-diff")

    def test_cosmetic_boundary(self):
        pair = {"label": "a", "gt_prob": 0.9, "pred_prob": 0.86, "iou": 0.9}
        self.assertEqual(triage.classify_gt([self.frame(0.1, pairs=[pair])])["verdict"], "cosmetic")

    def test_confidence_drift_above_threshold_is_not_cosmetic(self):
        pair = {"label": "a", "gt_prob": 0.9, "pred_prob": 0.7, "iou": 0.95}
        self.assertEqual(triage.classify_gt([self.frame(0.2, pairs=[pair])])["verdict"], "borderline")

    def test_many_missing_boxes_are_significant(self):
        pair = {"label": "a", "gt_prob": 0.9, "pred_prob": 0.9, "iou": 1.0}
        frames = [self.frame(1.5, missed=1, pairs=[pair]) for _ in range(10)]
        self.assertEqual(triage.classify_gt(frames)["verdict"], "significant")

    def test_no_output_when_nothing_matches(self):
        frames = [self.frame(1.5 * 3, missed=3) for _ in range(10)]
        self.assertEqual(triage.classify_gt(frames)["verdict"], "no-output")

    def test_rare_unmatched_boxes_do_not_block_cosmetic(self):
        pair = {"label": "a", "gt_prob": 0.9, "pred_prob": 0.9, "iou": 0.85}
        frames = [self.frame(0.2, pairs=[pair]) for _ in range(199)] + [self.frame(1.7, missed=1, pairs=[pair])]
        self.assertEqual(triage.classify_gt(frames)["verdict"], "cosmetic")

    def test_negative_confidence_is_ignored(self):
        pair = {"label": "a", "gt_prob": -1, "pred_prob": 0.9, "iou": 0.99}
        result = triage.classify_gt([self.frame(0.01, pairs=[pair])])
        self.assertEqual(result["verdict"], "cosmetic")
        self.assertIsNone(result["metrics"]["max_conf_delta"])


class RenderingSafetyTest(unittest.TestCase):
    def test_fence_is_longer_than_backticks_in_evidence(self):
        fenced = triage._fence(["a ``` b", "c"])  # pylint: disable=protected-access
        self.assertTrue(fenced.startswith("````\n"))
        self.assertTrue(fenced.endswith("\n````"))

    def test_cell_escapes_table_and_html(self):
        self.assertEqual(triage._cell("a|b <i>`x`"), "a\\|b &lt;i&gt;'x'")  # pylint: disable=protected-access

    def test_clean_log_removes_timestamp_and_ansi(self):
        lines = triage.clean_log("2026-12-09T10:00:00.1234567Z \x1b[31mred\x1b[0m\n")
        self.assertEqual(lines, ["red"])


class FrameworkXmlTest(unittest.TestCase):
    HEADER = ("frames failed/compared {ff}/{ft} ({pct}%)\nbbox pairs failed/compared {pf}/{pt} (4.88%)\n"
              "|   gt_prob |   pred_prob |      iou |   iou_ok | prob_ok   |   timestamp |\n"
              "|-----------+-------------+----------+----------+-----------+-------------|\n")
    ROW = "|  {gt}  |    {pred}  | {iou} |        {iou_ok} | {prob_ok}      |           {ts} |\n"

    def message(self, rows, ff=195, ft=389, pf=620, pt=1245):
        text = self.HEADER.format(ff=ff, ft=ft, pct=round(100 * ff / ft, 2), pf=pf, pt=pt)
        return text + "".join(self.ROW.format(ts=i * 33, **row) for i, row in enumerate(rows)) + "...<truncated>"

    def geometry_rows(self, iou, count=3):
        return [{"gt": 0.9, "pred": 0.9, "iou": iou, "iou_ok": 0, "prob_ok": "True"}] * count

    def test_parses_framework_numbers_and_rows(self):
        fw = triage.parse_framework_failure(self.message(self.geometry_rows(0.854599)))
        self.assertEqual((fw["kind"], fw["frames_failed"], fw["frames_total"]), ("comparison", 195, 389))
        self.assertEqual((fw["pairs_failed"], fw["pairs_total"]), (620, 1245))
        self.assertEqual(len(fw["rows"]), 3)
        self.assertFalse(fw["rows"][0]["iou_ok"])
        self.assertTrue(fw["rows"][0]["prob_ok"])

    def test_attribute_normalised_to_one_line_still_parses(self):
        flat = self.message(self.geometry_rows(0.76)).replace("\n", " ")
        self.assertEqual(len(triage.parse_framework_failure(flat)["rows"]), 3)

    def verdict(self, rows, **kwargs):
        fw = triage.parse_framework_failure(self.message(rows, **kwargs))
        return triage.classify_framework(fw)

    def test_geometry_only_drift_is_cosmetic(self):
        result = self.verdict(self.geometry_rows(0.854599))
        self.assertEqual(result["verdict"], "cosmetic")
        self.assertIn("195/389 frames failed (50.13%)", result["details"])
        self.assertIn("620/1245 pairs failed", result["details"])

    def test_larger_displacement_is_borderline(self):
        self.assertEqual(self.verdict(self.geometry_rows(0.76))["verdict"], "borderline")

    def test_extra_detections_in_many_frames_are_significant(self):
        rows = [{"gt": -1, "pred": 0.93, "iou": 0, "iou_ok": "False", "prob_ok": "False"}] * 3
        result = self.verdict(rows, ff=213, ft=425, pf=213, pt=4367)
        self.assertEqual(result["verdict"], "significant")
        self.assertIn("3 extra detection(s)", result["details"])

    def test_few_missed_detections_are_borderline(self):
        rows = [{"gt": 0.9, "pred": -1, "iou": 0, "iou_ok": "False", "prob_ok": "False"}]
        self.assertEqual(self.verdict(rows, ff=13, ft=389, pf=13, pt=1245)["verdict"], "borderline")

    def test_diff_report_refines_min_iou(self):
        fw = triage.parse_framework_failure(self.message(self.geometry_rows(0.854599)))
        refined = triage.classify_framework(fw, {"metrics": {"min_iou": 0.5, "max_conf_delta": None}})
        self.assertEqual(refined["verdict"], "significant")

    def test_pipeline_error_names_the_missing_file(self):
        message = ("Process return code 255ERROR: from element /GstPipeline:pipeline0/GstFileSrc:filesrc0: Resource "
                   'not found.\nAdditional debug info:\n../gstfilesrc.c(585): gst_file_src_start (): No such file '
                   '"/tmp/video-examples/Pexels_Videos_4786_missing.mp4"\nERROR: pipeline doesn\'t want to preroll.')
        result = triage.classify_framework(triage.parse_framework_failure(message))
        self.assertEqual(result["verdict"], "pipeline-error")
        self.assertEqual(result["details"], "input file not found: /tmp/video-examples/Pexels_Videos_4786_missing.mp4")

    def test_unknown_message_is_a_framework_error(self):
        result = triage.classify_framework(triage.parse_framework_failure("FileExistsError: file is empty"))
        self.assertEqual(result["verdict"], "framework-error")

    def write_run(self, directory, xml_text):
        name = "DLS_functional_tests_ARL_on_host_ubuntu24_results_initial"
        folder = os.path.join(directory, "DLS_functional_tests_ARL_on_host_ubuntu24_results")
        os.makedirs(folder)
        with open(os.path.join(folder, name + ".txt"), "w", encoding="utf-8") as handle:
            handle.write("[! FAIL !] yolo11s_CPU (test_case_0)\n[! FAIL !] yolov10s_CPU (test_case_0)\n")
        if xml_text is not None:
            with open(os.path.join(folder, name + ".xml"), "w", encoding="utf-8") as handle:
                handle.write(xml_text)

    def test_collect_functional_uses_the_junit_report(self):
        xml_text = ('<testsuites><testsuite name="yolo11s_CPU"><testcase name="test_case_0"><failure message="'
                    + self.message(self.geometry_rows(0.854599)).replace("<", "&lt;").replace('"', "&quot;")
                    + '"/></testcase></testsuite><testsuite name="yolov10s_CPU"><testcase name="test_case_0">'
                      '<failure message="Process return code 255 No such file &quot;/tmp/x.mp4&quot;"/>'
                      '</testcase></testsuite></testsuites>')
        with tempfile.TemporaryDirectory() as directory:
            self.write_run(directory, xml_text)
            result = triage.collect_functional(directory)
        verdicts = {f.test: f.gt["verdict"] for f in result.failures}
        self.assertEqual(verdicts, {"yolo11s_CPU": "cosmetic", "yolov10s_CPU": "pipeline-error"})
        self.assertEqual(result.failures[0].framework["frames_failed"], 195)

    def test_missing_or_broken_xml_leaves_failures_without_verdict(self):
        for xml_text in (None, "<testsuites><oops"):
            with tempfile.TemporaryDirectory() as directory:
                self.write_run(directory, xml_text)
                result = triage.collect_functional(directory)
            self.assertEqual(len(result.failures), 2)
            self.assertTrue(all(f.gt is None and f.framework is None for f in result.failures))


class StepWindowTest(unittest.TestCase):
    LOG = "\n".join([
        "2026-12-11T10:00:00.1000000Z early step output openvino*",
        "2026-12-11T10:00:10.0000000Z \x1b[31mfailing step output\x1b[0m",
        "2026-12-11T10:00:11.5000000Z ##[error]Process completed with exit code 1.",
        "2026-12-11T10:05:00.0000000Z later step output",
    ])

    def test_keeps_only_the_failed_step_window(self):
        step = {"started_at": "2026-12-11T10:00:09Z", "completed_at": "2026-12-11T10:00:11.000Z"}
        self.assertEqual(triage.step_lines(self.LOG, step),
                         ["failing step output", "##[error]Process completed with exit code 1."])

    def test_handles_utc_offsets(self):
        step = {"started_at": "2026-12-11T11:00:09.000+01:00", "completed_at": "2026-12-11T11:00:11.000+01:00"}
        self.assertEqual(len(triage.step_lines(self.LOG, step)), 2)

    def test_falls_back_to_whole_log_without_window(self):
        self.assertEqual(len(triage.step_lines(self.LOG, {})), 4)
        far = {"started_at": "2020-01-01T00:00:00Z", "completed_at": "2020-01-01T00:00:01Z"}
        self.assertEqual(len(triage.step_lines(self.LOG, far)), 4)


class ScopeTest(unittest.TestCase):
    def test_scope_counts_only_platforms_of_the_same_mode(self):
        functional = triage.Functional(platforms={"ARL_docker_ubuntu24", "ARL_on_host_ubuntu24", "PTL_on_host_ubuntu26"})
        functional.failures.append(triage.FailedTest("t", "ARL", "on_host", "ubuntu24", "1s"))
        self.assertIn("1/2 on_host platform(s)", triage.render([], functional, {}, 0) + "\n".join(
            triage._functional_section(functional)))  # pylint: disable=protected-access


class DockerCompileFailureTest(unittest.TestCase):
    SRC = "/home/dlstreamer/dlstreamer/src/monolithic/gst/common/logger_functions.cpp"
    DOCKER_LOG = [
        f"#61 18.58 {SRC}:19:30: error: 'x_missing' was not declared in this scope",
        f"#61 18.59 {SRC}:20:12: error: 'y_typo' was not declared in this scope",
        f"18.59 {SRC}:20:12: error: 'y_typo' was not declared in this scope",
        "#61 18.59 cc1plus: all warnings being treated as errors",
        "#61 19.05 make[1]: *** [CMakeFiles/Makefile2:2980: common/all] Error 2",
        '#61 ERROR: process "/bin/bash -c cmake && make" did not complete successfully: exit code: 2',
    ]

    def job(self, name, steps=("Build",)):
        return {"name": name, "html_url": f"https://x/{name}", "steps": [
            {"name": step, "number": i + 1, "conclusion": "failure"} for i, step in enumerate(steps)]}

    def test_buildkit_prefixes_are_stripped_and_duplicates_collapse(self):
        report = triage.analyze_job(self.job("DLS BUILD: img"), self.DOCKER_LOG, triage.Functional())
        compile_finding = report.findings[0]
        self.assertEqual(compile_finding.title, "Compilation failed: 2 distinct error(s)")
        self.assertTrue(compile_finding.evidence[0].startswith("/home/dlstreamer"))

    def test_wrappers_do_not_repeat_the_compiler_output(self):
        report = triage.analyze_job(self.job("DLS BUILD: img"), self.DOCKER_LOG, triage.Functional())
        titles = [f.title for f in report.findings]
        self.assertFalse(any(t.startswith("Build tool reported failure") for t in titles))
        docker = next(f for f in report.findings if f.title.startswith("Docker build step failed"))
        self.assertEqual(len(docker.evidence), 1)
        self.assertTrue(docker.evidence[0].startswith("ERROR: process"))

    def test_same_error_in_several_jobs_is_reported_once(self):
        msvc = ["C:\\repo\\src\\monolithic\\gst\\common\\logger_functions.cpp(19,30): error C3861: 'x_missing': not found"]
        reports = [
            triage.analyze_job(self.job("Img A", ("Build", "Install", "Run tests")), self.DOCKER_LOG,
                               triage.Functional()),
            triage.analyze_job(self.job("Img B"), [line.replace("#61 ", "#64 ") for line in self.DOCKER_LOG],
                               triage.Functional()),
            triage.analyze_job(self.job("Windows"), msvc, triage.Functional()),
        ]
        markdown = triage.render(reports, triage.Functional(), {"run_id": "1", "run_url": "u"}, 0)
        self.assertEqual(markdown.count("<b>Same root cause in"), 1)
        self.assertIn("<b>Same root cause in 3 jobs:</b> Compilation failed", markdown)
        self.assertIn("2 later step(s) also failed (likely consequences): `Install`, `Run tests`", markdown)
        self.assertEqual(markdown.split("### Details per job")[1].count("logger_functions.cpp"), 2)

    def test_different_errors_stay_in_separate_sections(self):
        other = ["/a/src/other/file.cpp:5:1: error: boom"]
        reports = [triage.analyze_job(self.job("Img A"), self.DOCKER_LOG, triage.Functional()),
                   triage.analyze_job(self.job("Img B"), other, triage.Functional())]
        markdown = triage.render(reports, triage.Functional(), {"run_id": "1", "run_url": "u"}, 0)
        self.assertNotIn("Same root cause", markdown)
        self.assertIn("<b>Img A</b>", markdown)
        self.assertIn("<b>Img B</b>", markdown)


class RealLogRegressionTest(unittest.TestCase):
    def test_arl_results_belong_only_to_the_deb_test_job(self):
        functional = triage.Functional()
        functional.failures.append(triage.FailedTest("yolo11s_CPU", "ARL", "on_host", "ubuntu24", "1s"))
        suffix = "[ARL] Build and test ubuntu24 .debs & deb imgs"
        cases = [
            ("DLS TEST: Optimizer / " + suffix, "Install DL Streamer on-host",
             "E: Failed to fetch http://security.ubuntu.com/ubuntu/package.deb  404 Not Found", "infra"),
            ("DLS BUILD: dev imgs & run unit tests / [ARL] Build dev ubuntu24 imgs and run unit", "Build dev debug img",
             'ERROR: process "/bin/bash -c apt-get update" did not complete successfully: exit code: 100', "build"),
            ("DLS BUILD & TEST: .deb pkgs & img / " + suffix, "Check and display host test results", "", "test"),
        ]
        for name, step, line, expected in cases:
            with self.subTest(name=name):
                job = {"name": name, "steps": [{"name": step, "number": 1, "conclusion": "failure"}]}
                report = triage.analyze_job(job, [line], functional)
                self.assertEqual(report.findings[0].kind, expected)
                self.assertEqual(any("yolo11s_CPU" in finding.title for finding in report.findings), expected == "test")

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
        report = triage.analyze_job(job, lines, triage.Functional())
        self.assertEqual(report.cause, "Likely infrastructure / flaky - rerun the job")
        self.assertEqual(report.findings[0].kind, "infra")
        self.assertEqual(report.findings[-1].title, "Package not found in the distro repository")

    def test_missing_package_without_outage_is_a_code_problem(self):
        job = {"name": "DLS BUILD: x", "steps": [{"name": "Install", "number": 1, "conclusion": "failure"}]}
        report = triage.analyze_job(job, ["E: Unable to locate package foo"], triage.Functional())
        self.assertEqual(report.cause, "Problem in the change or its tests")

    def test_yamllint_github_format(self):
        lines = ["##[group]./.yamllint", '##[warning]1:1 [document-start] missing document start "---"',
                 "##[endgroup]", "##[group]./tests/demo.yaml",
                 "##[error]3:2 syntax error: expected <block end>, but found '<block mapping start>' (syntax)",
                 "##[endgroup]"]
        finding = triage.scan_yamllint(lines)[0]
        self.assertEqual(finding.title, "yamllint: 1 error(s), 1 warning(s)")
        self.assertTrue(finding.evidence[0].startswith("tests/demo.yaml:3:2 error syntax error"))

    def test_yamllint_lists_only_errors_when_present(self):
        lines = ["##[group]./a.yaml", "##[warning]1:1 [document-start] x", "##[error]3:2 syntax error: y (syntax)"]
        finding = triage.scan_yamllint(lines)[0]
        self.assertEqual(len(finding.evidence), 1)
        self.assertEqual(triage.scan_yamllint(lines[:2])[0].evidence, ["a.yaml:1:1 warning [document-start] x"])

    def test_image_size_evidence_from_step_env(self):
        lines = ["env:", "  CURRENT_IMAGE_SIZE_U24: 5400", "  CURRENT_IMAGE_SIZE_U26: 5000",
                 "  EXPECTED_SIZE_MB_DEV_U24: 5100", "  EXPECTED_SIZE_MB_DEV_U26: 5000", '  THRESHOLD_SIZE_MB: "100"']
        self.assertEqual(triage.size_check_evidence(lines), [
            "U24: current 5400 MB, expected 5100 MB, diff +300 MB, allowed +/-100 MB <-- outside range",
            "U26: current 5000 MB, expected 5000 MB, diff +0 MB, allowed +/-100 MB"])
        job = {"name": "Check DEV Image Size", "steps": [{"name": "Validate", "number": 2, "conclusion": "failure"}]}
        report = triage.analyze_job(job, lines + ["\u274c Docker image size check failed"], triage.Functional())
        self.assertIn("U24: current 5400 MB", report.findings[0].evidence[0])

    def test_image_size_evidence_lists_the_failing_image_first(self):
        lines = ["  CURRENT_IMAGE_SIZE_U24: 5000", "  CURRENT_IMAGE_SIZE_U26: 5400",
                 "  EXPECTED_SIZE_MB_DEV_U24: 5000", "  EXPECTED_SIZE_MB_DEV_U26: 5000", '  THRESHOLD_SIZE_MB: "100"']
        evidence = triage.size_check_evidence(lines)
        self.assertTrue(evidence[0].startswith("U26:") and evidence[0].endswith("<-- outside range"))

    def test_image_size_signature_ignores_echoed_script(self):
        job = {"name": "Check DEV Image Size", "steps": [{"name": "Validate", "number": 2, "conclusion": "failure"}]}
        script_only = ['  echo "\u274c Docker image size check failed"', "  exit 1"]
        self.assertEqual(triage.analyze_job(job, script_only, triage.Functional()).cause, "Unknown - see log")
        output = script_only + ["\u274c Docker image size check failed"]
        report = triage.analyze_job(job, output, triage.Functional())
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
        report = triage.analyze_job(job, triage.clean_log(self.LOG), triage.Functional())
        self.assertEqual(report.cause, "Likely infrastructure / flaky - rerun the job")
        self.assertEqual(report.findings[0].title, "Package repository unavailable: snapshot.ppa.launchpadcontent.net")
        self.assertEqual(report.findings[-1].title, "Docker build step failed")
        self.assertEqual(report.later_failed, 2)

    def test_compile_error_still_wins_over_wrapper_and_infra(self):
        lines = ["/a/b.cpp:1:2: error: boom", "make: *** [all] Error 2", "Could not resolve host: x"]
        job = {"name": "DLS BUILD: make build", "steps": [{"name": "Build", "number": 1, "conclusion": "failure"}]}
        report = triage.analyze_job(job, lines, triage.Functional())
        self.assertEqual(report.cause, "Problem in the change or its tests")
        self.assertTrue(report.findings[0].title.startswith("Compilation failed"))


class GhSourceLogTest(unittest.TestCase):
    def run_log(self, fake_gh):
        original = triage._gh  # pylint: disable=protected-access
        triage._gh = fake_gh  # pylint: disable=protected-access
        try:
            return triage.GhSource("o/r", "1").log(7)
        finally:
            triage._gh = original  # pylint: disable=protected-access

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
            code = triage.main(["--source-dir", DEMO, "--artifacts-dir", os.path.join(DEMO, "artifacts"),
                                "--out-dir", out, "--repo", "o/r", "--run-id", "9"])
            self.assertEqual(code, 0)
            for name in ("triage.md", "comment.md", "triage.json"):
                self.assertTrue(os.path.getsize(os.path.join(out, name)) > 0)

    def test_rejects_non_numeric_pr(self):
        with self.assertRaises(SystemExit):
            triage.main(["--source-dir", DEMO, "--pr", "1; rm -rf /"])


if __name__ == "__main__":
    unittest.main()
