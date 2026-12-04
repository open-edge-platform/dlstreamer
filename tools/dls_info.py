#!/usr/bin/env python3

/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

"""Read-only DL Streamer environment diagnostics; Python standard library only."""
import argparse
import json
import os
import platform
import shutil
import subprocess
import sys

DEFAULT_PLUGINS = ("gvadetect", "gvaclassify", "gvainference", "gvawatermark", "gvametaconvert")


def probe(command, timeout=5):
    """Run a fixed, argument-vector command without a shell."""
    try:
        completed = subprocess.run(command, capture_output=True, text=True,
                                   timeout=timeout, check=False)
        return {"status": "ok" if completed.returncode == 0 else "error",
                "returncode": completed.returncode,
                "stdout": completed.stdout.strip()[:4096],
                "stderr": completed.stderr.strip()[:2048]}
    except FileNotFoundError:
        return {"status": "not_found"}
    except subprocess.TimeoutExpired:
        return {"status": "timeout"}
    except OSError as exc:
        return {"status": "error", "error": type(exc).__name__}


def collect(plugins=DEFAULT_PLUGINS):
    result = {"schema_version": 1, "system": {"os": platform.system(),
              "release": platform.release(), "architecture": platform.machine()},
              "executables": {}, "plugins": {}}
    for name, cmd in (("gst-launch-1.0", ["gst-launch-1.0", "--version"]),
                      ("gst-inspect-1.0", ["gst-inspect-1.0", "--version"]),
                      ("python3", [sys.executable, "--version"])):
        result["executables"][name] = {"path": shutil.which(cmd[0]) if name != "python3" else sys.executable,
                                         "probe": probe(cmd)}
    for plugin in plugins:
        result["plugins"][plugin] = probe(["gst-inspect-1.0", plugin])
    result["openvino"] = probe([sys.executable, "-c",
        "import importlib.metadata as m; print(m.version('openvino'))"])
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--format", choices=("text", "json"), default="text")
    parser.add_argument("--output", help="Write report to this file instead of stdout")
    parser.add_argument("--check-plugins", action="store_true", help="Exit nonzero if any checked plugin is unavailable")
    parser.add_argument("--plugin", action="append", dest="plugins", help="Check specified plugin(s) instead of defaults; repeatable")
    args = parser.parse_args(argv)
    plugins = args.plugins if args.plugins is not None else DEFAULT_PLUGINS
    if any(not p or not all(c.isalnum() or c in '_-' for c in p) for p in plugins):
        parser.error("plugin names must contain only letters, digits, underscores or hyphens")
    report = collect(plugins)
    if args.format == "json":
        content = json.dumps(report, indent=2, sort_keys=True) + "\n"
    else:
        lines = ["DL Streamer environment diagnostics", "System: " + str(report["system"])]
        for name, value in report["executables"].items():
            lines.append(f"{name}: {value['probe']['status']} ({value['path'] or 'not found'})")
        lines.append("OpenVINO: " + report["openvino"]["status"])
        lines.extend(f"Plugin {name}: {value['status']}" for name, value in report["plugins"].items())
        content = "\n".join(lines) + "\n"
    if args.output:
        with open(args.output, "w", encoding="utf-8") as stream:
            stream.write(content)
    else:
        print(content, end="")
    return int(args.check_plugins and any(v["status"] != "ok" for v in report["plugins"].values()))


if __name__ == "__main__":
    sys.exit(main())
