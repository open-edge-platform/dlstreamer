# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
"""Run: python -m unittest discover -s .github/actions/common/ci-failure-triage/tests"""
import contextlib
import importlib.util
import io
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))

import autofix  # noqa: E402  pylint: disable=wrong-import-position,import-error

RULES_PATH = os.path.join(HERE, "..", "..", "license-namespace-checker", "rules-checker.py")
_SPEC = importlib.util.spec_from_file_location("rules_checker", RULES_PATH)
RULES = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(RULES)

SHARP = "# " + "=" * 78 + "\n# Copyright (C) {years} Intel Corporation\n#\n# SPDX-License-Identifier: MIT\n# " + "=" * 78 + "\n"


class LicenseFixTest(unittest.TestCase):
    def passes_the_license_check(self, name, content):
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, name)
            with open(path, "w", encoding="utf-8", newline="") as handle:
                handle.write(content)
            with open(path, encoding="utf-8", newline="") as handle, contextlib.redirect_stdout(io.StringIO()):
                return RULES.process_files(RULES.init(), [handle])

    def test_added_header_satisfies_the_checker_for_every_file_type(self):
        samples = {"a.py": "print(1)\n", "a.sh": "echo hi\n", "a.cpp": "int x;\n", "a.h": "int x;\n",
                   "a.c": "int x;\n", "a.hpp": "int x;\n", "a.bat": "echo off\n", "CMakeLists.txt": "project(x)\n"}
        for name, content in samples.items():
            fixed = autofix.fixed_license(name, content)
            self.assertIsNotNone(fixed, name)
            self.assertTrue(self.passes_the_license_check(name, fixed), name)

    def test_header_goes_below_the_shebang(self):
        fixed = autofix.fixed_license("run.sh", "#!/bin/bash\necho hi\n")
        self.assertTrue(fixed.startswith("#!/bin/bash\n# ====="))
        self.assertTrue(fixed.endswith("\necho hi\n"))

    def test_old_year_is_extended_to_the_current_one(self):
        old = SHARP.format(years=f"2018-{autofix.YEAR - 1}") + "print(1)\n"
        fixed = autofix.fixed_license("a.py", old)
        self.assertIn(f"Copyright (C) 2018-{autofix.YEAR} Intel Corporation", fixed)
        self.assertTrue(self.passes_the_license_check("a.py", fixed))

    def test_single_old_year_becomes_a_range(self):
        fixed = autofix.fixed_license("a.py", SHARP.format(years=str(autofix.YEAR - 1)) + "x = 1\n")
        self.assertIn(f"Copyright (C) {autofix.YEAR - 1}-{autofix.YEAR} Intel Corporation", fixed)

    def test_current_year_other_holders_and_year_lists_are_left_alone(self):
        self.assertIsNone(autofix.fixed_license("a.py", SHARP.format(years=str(autofix.YEAR)) + "x = 1\n"))
        self.assertIsNone(autofix.fixed_license("a.py", "# Copyright (C) 2020 Acme Corp\nx = 1\n"))
        self.assertIsNone(autofix.fixed_license("a.py", SHARP.format(years="2020, 2022") + "x = 1\n"))
        self.assertIsNone(autofix.fixed_license("a.txt", "plain text\n"))
        self.assertIsNone(autofix.fixed_license("a.py", ""))

    def test_windows_line_endings_are_kept(self):
        fixed = autofix.fixed_license("a.py", "print(1)\r\nprint(2)\r\n")
        self.assertNotIn("\n", fixed.replace("\r\n", ""))
        self.assertTrue(fixed.endswith("print(1)\r\nprint(2)\r\n"))


class YamlCommentFixTest(unittest.TestCase):
    def test_inline_comment_gets_two_spaces_and_a_space_after_the_hash(self):
        self.assertEqual(autofix.fixed_comment("uses: a/b@abc #7.0.1"), "uses: a/b@abc  # 7.0.1")
        self.assertEqual(autofix.fixed_comment("key: v # note"), "key: v  # note")
        self.assertEqual(autofix.fixed_comment("  #comment"), "  # comment")

    def test_correct_and_special_comments_are_kept(self):
        for line in ("key: v  # note", "# note", "#!shebang", "####", "#- item", "key: value", "key: v#frag"):
            self.assertEqual(autofix.fixed_comment(line), line, line)

    def test_hash_inside_quotes_is_not_a_comment(self):
        for line in ('key: "a #b"', "key: 'a #b'", 'key: "say \\" #b"', "key: 'it''s #b'", "key: [\"a #b\", c]"):
            self.assertEqual(autofix.fixed_comment(line), line, line)
        self.assertEqual(autofix.fixed_comment("key: 'x' #c"), "key: 'x'  # c")
        self.assertEqual(autofix.fixed_comment("msg: don't #x"), "msg: don't  # x")

    def test_block_scalars_are_left_alone(self):
        text = ("steps:\n  - run: |\n      echo hi #there\n      echo '#x'\n\n    name: n #c\n"
                "  - name: v >\n  - |\n    text #t\n  - key: >-\n      folded #f\n  after: a #b\n")
        fixed = autofix.fixed_yaml_comments(text)
        self.assertIn("echo hi #there", fixed)
        self.assertIn("text #t", fixed)
        self.assertIn("folded #f", fixed)
        self.assertIn("name: n  # c", fixed)
        self.assertIn("after: a  # b", fixed)

    def test_only_the_requested_lines_are_changed(self):
        text = "a: 1 #x\nb: 2 #y\nc: 3 #z\n"
        self.assertEqual(autofix.fixed_yaml_comments(text, {2}), "a: 1 #x\nb: 2  # y\nc: 3 #z\n")
        self.assertIsNone(autofix.fixed_yaml_comments(text, set()))
        self.assertIsNone(autofix.fixed_yaml_comments("a: 1  # ok\n"))

    def test_windows_line_endings_are_kept(self):
        self.assertEqual(autofix.fixed_yaml_comments("a: 1 #x\r\nb: 2\r\n"), "a: 1  # x\r\nb: 2\r\n")


def git(repo, *args):
    subprocess.run(["git", "-C", repo, "-c", "user.name=t", "-c", "user.email=t@example.com", *args],
                   check=True, capture_output=True)


class MainTest(unittest.TestCase):
    def test_patch_contains_the_license_fixes_of_the_changed_files(self):
        with tempfile.TemporaryDirectory() as repo, tempfile.TemporaryDirectory() as out:
            git(repo, "init")
            git(repo, "config", "core.autocrlf", "false")
            git(repo, "checkout", "-b", "main")
            old = SHARP.format(years=f"2018-{autofix.YEAR - 1}") + "print(1)\n"
            with open(os.path.join(repo, "old.py"), "w", encoding="utf-8", newline="") as handle:
                handle.write(old)
            with open(os.path.join(repo, "untouched.py"), "w", encoding="utf-8", newline="") as handle:
                handle.write(old)
            git(repo, "add", ".")
            git(repo, "commit", "-m", "base")
            git(repo, "checkout", "-b", "feature")
            with open(os.path.join(repo, "old.py"), "a", encoding="utf-8", newline="") as handle:
                handle.write("print(2)\n")
            with open(os.path.join(repo, "new.py"), "w", encoding="utf-8", newline="") as handle:
                handle.write("print(3)\n")
            git(repo, "add", ".")
            git(repo, "commit", "-m", "change")

            patch_path = os.path.join(out, "autofix.patch")
            self.assertEqual(autofix.main(["--repo-dir", repo, "--base", "main", "--out", patch_path]), 0)
            with open(patch_path, encoding="utf-8") as handle:
                patch = handle.read()
        self.assertIn("diff --git a/old.py b/old.py", patch)
        self.assertIn("diff --git a/new.py b/new.py", patch)
        self.assertNotIn("untouched.py", patch)
        self.assertIn(f"+# Copyright (C) 2018-{autofix.YEAR} Intel Corporation", patch)

    def test_nothing_to_fix_still_writes_a_non_empty_file(self):
        with tempfile.TemporaryDirectory() as repo, tempfile.TemporaryDirectory() as out:
            git(repo, "init")
            git(repo, "checkout", "-b", "main")
            with open(os.path.join(repo, "a.txt"), "w", encoding="utf-8") as handle:
                handle.write("x\n")
            git(repo, "add", ".")
            git(repo, "commit", "-m", "base")
            patch_path = os.path.join(out, "autofix.patch")
            autofix.main(["--repo-dir", repo, "--base", "main", "--out", patch_path])
            self.assertGreater(os.path.getsize(patch_path), 0)

    def test_yaml_fixes_touch_only_lines_added_by_the_pr(self):
        with tempfile.TemporaryDirectory() as repo, tempfile.TemporaryDirectory() as out:
            git(repo, "init")
            git(repo, "config", "core.autocrlf", "false")
            git(repo, "checkout", "-b", "main")
            with open(os.path.join(repo, "w.yaml"), "w", encoding="utf-8", newline="") as handle:
                handle.write("old: 1 #legacy\n")
            git(repo, "add", ".")
            git(repo, "commit", "-m", "base")
            git(repo, "checkout", "-b", "feature")
            with open(os.path.join(repo, "w.yaml"), "a", encoding="utf-8", newline="") as handle:
                handle.write("new: 2 #added\n")
            git(repo, "add", ".")
            git(repo, "commit", "-m", "change")

            patch_path = os.path.join(out, "autofix.patch")
            autofix.main(["--repo-dir", repo, "--base", "main", "--out", patch_path])
            with open(patch_path, encoding="utf-8") as handle:
                patch = handle.read()
        self.assertIn("+new: 2  # added", patch)
        self.assertNotIn("-old: 1", patch)


if __name__ == "__main__":
    unittest.main()
