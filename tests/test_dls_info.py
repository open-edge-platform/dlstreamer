/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

"""Standard-library unit tests for the read-only diagnostics CLI."""
import importlib.util
import io
from contextlib import redirect_stdout
from pathlib import Path
import unittest
from unittest.mock import patch

SCRIPT = Path(__file__).resolve().parents[1] / "tools" / "dls_info.py"
spec = importlib.util.spec_from_file_location("dls_info", SCRIPT)
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class ProbeTests(unittest.TestCase):
    def test_missing_executable(self):
        with patch.object(module.subprocess, "run", side_effect=FileNotFoundError):
            self.assertEqual(module.probe(["missing"])["status"], "not_found")

    def test_timeout(self):
        with patch.object(module.subprocess, "run", side_effect=module.subprocess.TimeoutExpired("cmd", 5)):
            self.assertEqual(module.probe(["slow"])["status"], "timeout")

    def test_failed_exit(self):
        from subprocess import CompletedProcess
        with patch.object(module.subprocess, "run", return_value=CompletedProcess([], 1, "", "failed")):
            self.assertEqual(module.probe(["bad"])["status"], "error")

    def test_json_output(self):
        fake = {"system": {}, "executables": {}, "openvino": {"status": "not_found"},
                "plugins": {"gvadetect": {"status": "ok"}}}
        output = io.StringIO()
        with patch.object(module, "collect", return_value=fake), redirect_stdout(output):
            self.assertEqual(module.main(["--format", "json", "--check-plugins"]), 0)
        self.assertIn('"gvadetect"', output.getvalue())

    def test_missing_plugin_exit(self):
        fake = {"system": {}, "executables": {}, "openvino": {"status": "not_found"},
                "plugins": {"gvadetect": {"status": "not_found"}}}
        with patch.object(module, "collect", return_value=fake), redirect_stdout(io.StringIO()):
            self.assertEqual(module.main(["--check-plugins"]), 1)

    def test_invalid_plugin_rejected(self):
        with self.assertRaises(SystemExit) as caught:
            module.main(["--plugin", "a;rm"])
        self.assertEqual(caught.exception.code, 2)


if __name__ == "__main__":
    unittest.main()
