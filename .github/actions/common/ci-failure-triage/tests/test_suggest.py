# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
"""Run: python -m unittest discover -s .github/actions/common/ci-failure-triage/tests"""
import json
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))

import suggest  # noqa: E402  pylint: disable=wrong-import-position,import-error
import triage  # noqa: E402  pylint: disable=wrong-import-position,import-error

SHA = "a" * 40
YEAR_PATCH = """\
diff --git a/old.py b/old.py
index 1111111..2222222 100644
--- a/old.py
+++ b/old.py
@@ -1,3 +1,3 @@
 # ====
-# Copyright (C) 2025 Intel Corporation
+# Copyright (C) 2025-2026 Intel Corporation
 #
"""
INSERT_PATCH = """\
diff --git a/new.py b/new.py
index 3333333..4444444 100644
--- a/new.py
+++ b/new.py
@@ -1,1 +1,3 @@
+# header 1
+# header 2
 print(1)
"""
PR_FILES = [{"filename": "new.py", "patch": "@@ -0,0 +1,1 @@\n+print(1)"},
            {"filename": "old.py", "patch": "@@ -10,3 +10,4 @@\n a\n+b\n c\n d"}]


class ParseTest(unittest.TestCase):
    def test_hunks_of_two_files(self):
        hunks = suggest.parse_patch(YEAR_PATCH + INSERT_PATCH)
        self.assertEqual([h.path for h in hunks], ["old.py", "new.py"])
        self.assertEqual(hunks[0].old, ["# ====", "# Copyright (C) 2025 Intel Corporation", "#"])
        self.assertEqual(hunks[1].new, ["# header 1", "# header 2", "print(1)"])
        self.assertEqual(hunks[1].old_start, 1)

    def test_diff_ranges_use_the_new_side_of_the_hunks(self):
        self.assertEqual(suggest.diff_ranges(PR_FILES), {"new.py": [(1, 1)], "old.py": [(10, 13)]})
        self.assertEqual(suggest.diff_ranges([{"filename": "big.bin"}]), {})


class LocateTest(unittest.TestCase):
    def hunk(self, patch):
        return suggest.parse_patch(patch)[0]

    def test_change_inside_the_diff_is_trimmed_to_the_changed_line(self):
        found = suggest.locate(self.hunk(YEAR_PATCH), [(1, 3)])
        self.assertEqual(found, (2, 2, ["# Copyright (C) 2025-2026 Intel Corporation"]))

    def test_change_outside_the_diff_cannot_be_suggested(self):
        self.assertIsNone(suggest.locate(self.hunk(YEAR_PATCH), [(10, 20)]))
        self.assertIsNone(suggest.locate(self.hunk(YEAR_PATCH), []))

    def test_insertion_keeps_a_context_line_to_anchor_on(self):
        self.assertEqual(suggest.locate(self.hunk(INSERT_PATCH), [(1, 1)]),
                         (1, 1, ["# header 1", "# header 2", "print(1)"]))

    def test_unsuggestable_hunks(self):
        windows = YEAR_PATCH.replace("Corporation\n", "Corporation\r\n")
        self.assertIsNone(suggest.locate(self.hunk(windows), [(1, 3)]))
        no_newline = YEAR_PATCH + "\\ No newline at end of file\n"
        self.assertIsNone(suggest.locate(self.hunk(no_newline), [(1, 3)]))

    def test_comment_has_a_range_for_several_lines_and_a_longer_fence_for_backticks(self):
        comment = suggest.build_comment("a.py", 3, 5, ["x ``` y"])
        self.assertEqual((comment["start_line"], comment["line"]), (3, 5))
        self.assertTrue(comment["body"].count("````suggestion") == 1)
        single = suggest.build_comment("a.py", 3, 3, ["x"])
        self.assertNotIn("start_line", single)
        self.assertIn(suggest.MARKER, single["body"])

    def test_plan_caps_the_number_of_suggestions(self):
        patch = "".join(f"diff --git a/f{i}.py b/f{i}.py\n--- a/f{i}.py\n+++ b/f{i}.py\n@@ -1,1 +1,1 @@\n-a\n+b\n"
                        for i in range(suggest.MAX_SUGGESTIONS + 3))
        ranges = {f"f{i}.py": [(1, 1)] for i in range(suggest.MAX_SUGGESTIONS + 3)}
        comments, rest = suggest.plan(suggest.parse_patch(patch), ranges)
        self.assertEqual((len(comments), rest), (suggest.MAX_SUGGESTIONS, 3))


class RunTest(unittest.TestCase):
    def setUp(self):
        self.calls, self.payloads = [], []
        self.existing_comments, self.existing_reviews, self.reject_review = [], [], False
        self.original = triage._gh  # pylint: disable=protected-access
        triage._gh = self.fake  # pylint: disable=protected-access

    def tearDown(self):
        triage._gh = self.original  # pylint: disable=protected-access

    def fake(self, args):
        endpoint = next(a for a in args if a.startswith("repos/"))
        method = args[args.index("--method") + 1] if "--method" in args else "GET"
        self.calls.append((method, endpoint))
        if "--input" in args:
            if self.reject_review and endpoint.endswith("/reviews"):
                raise RuntimeError("HTTP 422")
            with open(args[args.index("--input") + 1], encoding="utf-8") as handle:
                self.payloads.append((endpoint, json.load(handle)))
            return ""
        if method == "DELETE":
            return ""
        if "/files" in endpoint:
            return "\n".join(json.dumps(item) for item in PR_FILES)
        if endpoint.endswith("/comments?per_page=100"):
            return "\n".join(json.dumps(item) for item in self.existing_comments)
        return "\n".join(json.dumps({"body": body}) for body in self.existing_reviews)

    def posted(self, method="POST"):
        return [c for c in self.calls if c[0] == method]

    def test_suggestions_and_the_rest_in_one_review(self):
        suggest.run("o/r", "7", SHA, YEAR_PATCH + INSERT_PATCH)
        endpoint, review = self.payloads[0]
        self.assertTrue(endpoint.endswith("/pulls/7/reviews"))
        self.assertEqual((review["commit_id"], review["event"]), (SHA, "COMMENT"))
        self.assertEqual([c["path"] for c in review["comments"]], ["new.py"])
        self.assertIn("1 suggestion(s) below", review["body"])
        self.assertIn("1 more change(s)", review["body"])

    def test_unchanged_suggestions_are_not_posted_again(self):
        comments, _ = suggest.plan(suggest.parse_patch(INSERT_PATCH), suggest.diff_ranges(PR_FILES))
        self.existing_comments = [dict(comments[0], id=5, line=comments[0]["line"])]
        suggest.run("o/r", "7", SHA, INSERT_PATCH)
        self.assertEqual(self.posted(), [])
        self.assertEqual(self.posted("DELETE"), [])

    def test_stale_and_outdated_suggestions_are_deleted(self):
        comments, _ = suggest.plan(suggest.parse_patch(INSERT_PATCH), suggest.diff_ranges(PR_FILES))
        outdated = dict(comments[0], id=5, line=None)
        stale = {"id": 6, "path": "gone.py", "line": 3, "body": suggest.MARKER}
        self.existing_comments = [outdated, stale]
        suggest.run("o/r", "7", SHA, INSERT_PATCH)
        self.assertEqual(sorted(c[1] for c in self.posted("DELETE")),
                         ["repos/o/r/pulls/comments/5", "repos/o/r/pulls/comments/6"])
        self.assertEqual(len(self.payloads[0][1]["comments"]), 1)

    def test_empty_patch_only_cleans_up(self):
        self.existing_comments = [{"id": 6, "path": "gone.py", "line": 3, "body": suggest.MARKER}]
        suggest.run("o/r", "7", SHA, "\n")
        self.assertEqual(len(self.posted("DELETE")), 1)
        self.assertEqual(self.payloads, [])

    def test_body_only_review_is_not_repeated(self):
        suggest.run("o/r", "7", SHA, YEAR_PATCH)
        self.assertEqual(len(self.payloads), 1)
        self.assertEqual(self.payloads[0][1]["comments"], [])
        self.existing_reviews = [self.payloads[0][1]["body"]]
        self.payloads.clear()
        suggest.run("o/r", "7", SHA, YEAR_PATCH)
        self.assertEqual(self.payloads, [])

    def test_rejected_review_falls_back_to_single_comments(self):
        self.reject_review = True
        suggest.run("o/r", "7", SHA, INSERT_PATCH)
        self.assertEqual(len(self.payloads), 1)
        endpoint, comment = self.payloads[0]
        self.assertTrue(endpoint.endswith("/pulls/7/comments"))
        self.assertEqual(comment["commit_id"], SHA)

    def test_ai_suggestions_have_their_own_marker_and_wording(self):
        comment = suggest.build_comment("a.py", 3, 3, ["x"], kind="ai")
        self.assertIn(suggest.KINDS["ai"]["marker"], comment["body"])
        self.assertNotIn(suggest.KINDS["autofix"]["marker"], comment["body"])
        self.assertIn("AI model", comment["body"])
        body = suggest.review_body(1, 0, "ai")
        self.assertIn("`DLS_ci-fixes` artifact", body)
        automatic = suggest.review_body(1, 0)
        self.assertIn("`DLS_ci-fixes` artifact", automatic)
        self.assertIn("git apply autofix.patch", automatic)
        self.assertIn("git apply ai-fix.patch", body)

    def test_each_kind_only_looks_at_its_own_comments(self):
        queries = []
        triage._gh = lambda args: queries.append(" ".join(args)) or ""  # pylint: disable=protected-access
        suggest.bot_comments("o/r", "7", suggest.KINDS["ai"]["marker"])
        suggest.bot_review_bodies("o/r", "7", suggest.KINDS["ai"]["marker"])
        self.assertTrue(all(suggest.KINDS["ai"]["marker"] in q for q in queries))
        self.assertTrue(all(suggest.KINDS["autofix"]["marker"] not in q for q in queries))

    def test_rejects_bad_arguments(self):
        with self.assertRaises(SystemExit):
            suggest.main(["--repo", "o/r", "--pr", "1; x", "--sha", SHA, "--patch", "p"])
        with self.assertRaises(SystemExit):
            suggest.main(["--repo", "o/r", "--pr", "1", "--sha", "main", "--patch", "p"])


if __name__ == "__main__":
    unittest.main()
