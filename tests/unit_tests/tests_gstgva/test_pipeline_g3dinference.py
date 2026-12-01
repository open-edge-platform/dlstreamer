# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================

import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import ctypes
import importlib.util

import gi
gi.require_version("Gst", "1.0")
gi.require_version("GLib", "2.0")
from gi.repository import GLib, Gst  # pylint: disable=no-name-in-module, wrong-import-position

Gst.init([])

from tests_gstgva.utils import get_model_path  # pylint: disable=wrong-import-position

SCRIPT_DIR = os.path.dirname(os.path.realpath(__file__))
DLSTREAMER_ROOT = os.path.abspath(os.path.join(SCRIPT_DIR, "..", "..", ".."))
PREPARE_SCRIPT = os.path.join(
    DLSTREAMER_ROOT, "samples", "gstreamer", "gst_launch", "g3dinference", "g3dinference_prepare.sh"
)
# Expected detections were captured with the openvino_contrib PointPillars IR models and
# demo_data/000002.bin; they only match that model.
# z is the box CENTRE: g3dinference raises PointPillars' bottom-center z by h/2.
# yaw is the GstAnalytics3DODMtd yaw (counter-clockwise from +x to the length
# axis), i.e. pi/2 - PointPillars' theta, wrapped to [-pi, pi).
# The list covers the full post-processing output, down to confidence 0.45, so the
# pipeline under test must run with score-threshold=0. At the element's 0.7 default
# the four lowest-scoring boxes are filtered out and only 6 detections are produced.
EXPECTED_DETECTIONS = [
    {"label_id": 2, "confidence": 0.954, "bbox_3d": {"x": 10.403315544128418, "y": -4.837177753448486, "z": -0.7734637260437012, "w": 1.692104697227478, "l": 4.5549397468566895, "h": 1.5184109210968018, "yaw": 1.596224069595337}},
    {"label_id": 2, "confidence": 0.936, "bbox_3d": {"x": 18.695310592651367, "y": 5.6205010414123535, "z": -1.3262365460395813, "w": 1.5274709463119507, "l": 3.4749011993408203, "h": 1.4211682081222534, "yaw": 0.03592510521411896}},
    {"label_id": 2, "confidence": 0.918, "bbox_3d": {"x": 28.957921981811523, "y": 5.406683444976807, "z": -1.343119740486145, "w": 1.531412124633789, "l": 3.507960796356201, "h": 1.56046462059021, "yaw": 0.01942022331058979}},
    {"label_id": 2, "confidence": 0.914, "bbox_3d": {"x": 47.77565002441406, "y": -4.002121925354004, "z": -0.79103684425354, "w": 1.5788333415985107, "l": 3.7427563667297363, "h": 1.4949634075164795, "yaw": 0.9923058748245239}},
    {"label_id": 2, "confidence": 0.900, "bbox_3d": {"x": 23.92894744873047, "y": 5.494050979614258, "z": -1.4308125376701355, "w": 1.5495686531066895, "l": 3.7228798866271973, "h": 1.4438520669937134, "yaw": 0.024932580068707466}},
    {"label_id": 2, "confidence": 0.820, "bbox_3d": {"x": 5.6566572189331055, "y": -4.869320392608643, "z": -0.7845103740692139, "w": 1.5985325574874878, "l": 4.069395065307617, "h": 1.4478180408477783, "yaw": 1.7190730571746826}},
    {"label_id": 2, "confidence": 0.552, "bbox_3d": {"x": 56.1164436340332, "y": 0.08022300899028778, "z": -1.1501749157905579, "w": 1.688123345375061, "l": 3.9101309776306152, "h": 1.4751232862472534, "yaw": 0.0408601313829422}},
    {"label_id": 2, "confidence": 0.549, "bbox_3d": {"x": 34.539920806884766, "y": 5.468486309051514, "z": -1.4921138882637024, "w": 1.6812094449996948, "l": 4.142858982086182, "h": 1.4964956045150757, "yaw": -0.07112269103527069}},
    {"label_id": 2, "confidence": 0.530, "bbox_3d": {"x": 14.937199592590332, "y": 6.906136989593506, "z": -1.4318901896476746, "w": 1.5562783479690552, "l": 3.8965888023376465, "h": 1.4418131113052368, "yaw": -1.6440720558166504}},
    {"label_id": 2, "confidence": 0.450, "bbox_3d": {"x": 66.13455963134766, "y": 4.945899486541748, "z": -1.3224775195121765, "w": 1.5780829191207886, "l": 4.042502403259277, "h": 1.5297237634658813, "yaw": 0.11315150558948517}},
]


def _run_checked(command, env, description):
    result = subprocess.run(
        command,
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        env=env,
    )
    if result.returncode != 0:
        tail = "\n".join(result.stdout.strip().splitlines()[-20:])
        raise RuntimeError(f"{description} failed (exit code {result.returncode}):\n{tail}")


def find_openvino_cmake_dir():
    """Return the directory with OpenVINOConfig.cmake: $OpenVINO_DIR, the Python package, or /opt/intel/openvino."""
    candidates = []
    if os.environ.get("OpenVINO_DIR"):
        candidates.append(os.environ["OpenVINO_DIR"])
    spec = importlib.util.find_spec("openvino")
    if spec and spec.origin:
        package_dir = os.path.dirname(spec.origin)
        candidates.append(os.path.join(package_dir, "cmake"))
        candidates.append(os.path.join(os.path.dirname(os.path.dirname(package_dir)), "runtime", "cmake"))
    candidates.append("/opt/intel/openvino/runtime/cmake")

    for candidate in candidates:
        if os.path.isfile(os.path.join(candidate, "OpenVINOConfig.cmake")):
            return candidate
    raise RuntimeError(f"OpenVINOConfig.cmake not found; set OpenVINO_DIR. Searched: {candidates}")


def prepare_pointpillars_assets(test_class):
    """Build the PointPillars extension with cmake and run g3dinference_prepare.sh.

    Returns (generated config path, prepared sample data dir). Expects the test environment to provide
    MODELS_PATH/public/pointpillars/{FP16,ov_extensions,demo_data}, where ov_extensions/ holds the
    CMakeLists.txt and sources; POINTPILLARS_ROOT overrides the pointpillars directory. The extension is
    built in a temporary copy, so MODELS_PATH may be read-only; everything is removed when the test class
    finishes.
    """
    nn_model = get_model_path("pointpillars_ov_nn", precision="FP16")
    model_dir = os.path.dirname(nn_model)
    root = os.environ.get("POINTPILLARS_ROOT") or os.path.dirname(model_dir)

    cache_dir = tempfile.mkdtemp(prefix="g3dinference_pointpillars_")
    test_class.addClassCleanup(shutil.rmtree, cache_dir, ignore_errors=True)

    source_dir = os.path.join(cache_dir, "ov_extensions")
    build_dir = os.path.join(source_dir, "build")
    shutil.copytree(os.path.join(root, "ov_extensions"), source_dir, ignore=shutil.ignore_patterns("build"))

    env = os.environ.copy()
    _run_checked(
        [
            "cmake", "-S", source_dir, "-B", build_dir,
            "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_CXX_FLAGS=-fPIC",
            f"-DOpenVINO_DIR={find_openvino_cmake_dir()}",
        ],
        env,
        "PointPillars extension configure",
    )
    _run_checked(["cmake", "--build", build_dir, "--parallel"], env, "PointPillars extension build")

    env["POINTPILLARS_CACHE_DIR"] = cache_dir
    env["POINTPILLARS_MODEL_DIR"] = model_dir
    env["POINTPILLARS_EXTENSION_LIB"] = os.path.join(build_dir, "libov_pointpillars_extensions.so")
    env["POINTPILLARS_DATA_DIR"] = os.path.join(root, "demo_data")
    _run_checked(["bash", PREPARE_SCRIPT], env, "g3dinference_prepare.sh")

    return (
        os.path.join(cache_dir, "config", "pointpillars_ov_config.json"),
        os.path.join(cache_dir, "data"),
    )


SKIP_ON_WINDOWS = unittest.skipIf(sys.platform == "win32", "PointPillars extension build and libdlstreamer_gst_meta.so are Linux-only")


@SKIP_ON_WINDOWS
class TestG3DInference(unittest.TestCase):
    BOX_DELTA = 1e-2
    CONFIDENCE_DELTA = 2e-2

    @classmethod
    def setUpClass(cls):
        cls.config_file, cls.data_dir = prepare_pointpillars_assets(cls)
        cls._lidar_meta_lib = ctypes.CDLL("libdlstreamer_gst_meta.so")
        cls._lidar_meta_lib.add_lidar_meta.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_size_t, ctypes.c_uint64,
                                                       ctypes.c_uint]
        cls._lidar_meta_lib.add_lidar_meta.restype = ctypes.c_void_p

    def setUp(self):
        self.test_dir = tempfile.mkdtemp(prefix="g3dinference_test_")
        self.test_output = os.path.join(self.test_dir, "g3dinference_output.json")
        self.pc_file = os.path.join(self.data_dir, "000002.bin")
        self.pc_index = int(os.path.splitext(os.path.basename(self.pc_file))[0])
        self.pc_pattern = os.path.join(self.data_dir, "%06d.bin")

    def tearDown(self):
        shutil.rmtree(self.test_dir, ignore_errors=True)

    def _write_bin_file(self, file_name, float_values):
        file_path = os.path.join(self.test_dir, file_name)
        with open(file_path, "wb") as handle:
            if float_values:
                handle.write(struct.pack(f"{len(float_values)}f", *float_values))
        return file_path

    def _build_filesrc_pipeline(self, input_path, config_path=None, output_path=None):
        pipeline = (
            f'filesrc location="{input_path}" ! '
            f'capsfilter caps=application/octet-stream ! '
            f'g3dlidarparse ! '
            f'g3dinference device=CPU'
        )
        if config_path is not None:
            pipeline += f' config="{config_path}"'

        if output_path is None:
            return pipeline + ' ! fakesink'

        return (
            pipeline
            + f' ! gvametaconvert add-tensor-data=true format=json json-indent=2 '
            + f'! gvametapublish file-format=2 file-path="{output_path}" ! '
            + 'fakesink'
        )

    def _build_appsrc_lidar_pipeline(self, config_path=None, output_path=None):
        pipeline = 'appsrc name=mysrc emit-signals=true format=time caps=application/x-lidar ! g3dinference device=CPU'
        if config_path is not None:
            pipeline += f' config="{config_path}"'

        if output_path is None:
            return pipeline + ' ! fakesink'

        return (
            pipeline
            + f' ! gvametaconvert add-tensor-data=true format=json json-indent=2 '
            + f'! gvametapublish file-format=2 file-path="{output_path}" ! '
            + 'fakesink'
        )

    def _run_pipeline(self, pipeline):
        exceptions = []
        gst_pipeline = Gst.parse_launch(pipeline)
        bus = gst_pipeline.get_bus()

        state_change = gst_pipeline.set_state(Gst.State.PLAYING)

        timeout = 5 * Gst.SECOND
        drain_timeout = Gst.SECOND // 2
        saw_error = False
        saw_eos = False

        while True:
            wait_timeout = drain_timeout if saw_error else timeout
            msg = bus.timed_pop_filtered(wait_timeout, Gst.MessageType.ERROR | Gst.MessageType.EOS)

            if msg is None:
                break

            if msg.type is Gst.MessageType.ERROR:
                exceptions.append(msg.parse_error())
                saw_error = True
                continue

            if msg.type is Gst.MessageType.EOS:
                saw_eos = True
                if not saw_error:
                    break

        if state_change == Gst.StateChangeReturn.FAILURE and not exceptions:
            exceptions.append((RuntimeError("Pipeline failed to start"), None))

        gst_pipeline.set_state(Gst.State.NULL)

        return exceptions

    def _run_lidar_appsrc_pipeline(self, payload_bytes, lidar_point_count, config_path=None, output_path=None):
        pipeline = self._build_appsrc_lidar_pipeline(config_path, output_path)
        exceptions = []
        gst_pipeline = Gst.parse_launch(pipeline)
        bus = gst_pipeline.get_bus()

        appsrc = gst_pipeline.get_by_name("mysrc")

        def on_need_data(src, _length):
            if payload_bytes:
                buffer = Gst.Buffer.new_allocate(None, len(payload_bytes), None)
                buffer.fill(0, payload_bytes)
            else:
                buffer = Gst.Buffer.new()

            meta = self.__class__._lidar_meta_lib.add_lidar_meta(
                hash(buffer),
                lidar_point_count,
                0,
                int(Gst.CLOCK_TIME_NONE),
                0,
            )
            self.assertIsNotNone(meta, "Failed to attach LidarMeta")

            src.emit("push-buffer", buffer)
            src.emit("end-of-stream")

        appsrc.connect("need-data", on_need_data)

        state_change = gst_pipeline.set_state(Gst.State.PLAYING)

        timeout = 5 * Gst.SECOND
        drain_timeout = Gst.SECOND // 2
        saw_error = False

        while True:
            wait_timeout = drain_timeout if saw_error else timeout
            msg = bus.timed_pop_filtered(wait_timeout, Gst.MessageType.ERROR | Gst.MessageType.EOS)

            if msg is None:
                break

            if msg.type is Gst.MessageType.ERROR:
                exceptions.append(msg.parse_error())
                saw_error = True
                continue

            if msg.type is Gst.MessageType.EOS and not saw_error:
                break

        if state_change == Gst.StateChangeReturn.FAILURE and not exceptions:
            exceptions.append((RuntimeError("Pipeline failed to start"), None))

        gst_pipeline.set_state(Gst.State.NULL)

        return exceptions

    def _make_lidar_buffer(self, payload_bytes, lidar_point_count, pts):
        buffer = Gst.Buffer.new_allocate(None, len(payload_bytes), None)
        buffer.fill(0, payload_bytes)
        buffer.pts = pts
        meta = self.__class__._lidar_meta_lib.add_lidar_meta(
            hash(buffer), lidar_point_count, 0, int(Gst.CLOCK_TIME_NONE), 0
        )
        self.assertIsNotNone(meta, "Failed to attach LidarMeta")
        return buffer

    def _read_point_cloud(self):
        if not os.path.exists(self.pc_file):
            self.skipTest(f"Point cloud file not found: {self.pc_file}")
        with open(self.pc_file, "rb") as handle:
            payload_bytes = handle.read()
        return payload_bytes, len(payload_bytes) // (4 * 4)

    @staticmethod
    def _pop_errors(bus):
        errors = []
        while True:
            msg = bus.pop_filtered(Gst.MessageType.ERROR)
            if msg is None:
                return errors
            errors.append(msg.parse_error())

    @staticmethod
    def _format_pipeline_exception(exception):
        if isinstance(exception, tuple):
            error = exception[0] if len(exception) > 0 else None
            debug = exception[1] if len(exception) > 1 else None
            formatted = []
            if error is not None:
                formatted.append(getattr(error, "message", str(error)))
            if debug:
                formatted.append(str(debug))
            if formatted:
                return " | ".join(formatted)
        return str(exception)

    def _assert_pipeline_error_contains(self, runner, expected_message):
        formatted_exceptions = [self._format_pipeline_exception(exception) for exception in runner.exceptions]
        self.assertNotEqual(len(formatted_exceptions), 0, "Pipeline was expected to fail")
        joined = "\n".join(formatted_exceptions)
        self.assertIn(expected_message, joined, f"Expected '{expected_message}' in pipeline errors:\n{joined}")

    def _extract_detected_objects(self, payload):
        objects = payload.get("objects")
        self.assertIsInstance(objects, list, "JSON output must contain an 'objects' array")

        parsed_objects = []
        for obj in objects:
            bbox_3d = obj.get("bbox_3d", {})
            parsed_objects.append(
                {
                    "label_id": obj.get("label_id"),
                    "confidence": obj.get("confidence"),
                    "bbox_3d": {
                        "x": bbox_3d.get("x"),
                        "y": bbox_3d.get("y"),
                        "z": bbox_3d.get("z"),
                        "w": bbox_3d.get("w"),
                        "l": bbox_3d.get("l"),
                        "h": bbox_3d.get("h"),
                        "yaw": bbox_3d.get("yaw"),
                    },
                }
            )

        return sorted(parsed_objects, key=lambda item: item["confidence"], reverse=True)

    def _print_detection_debug(self, actual, expected, index):
        print(f"[g3dinference][debug] object {index}")
        print(
            "  label_id: "
            f"actual={actual['label_id']} expected={expected['label_id']}"
        )
        print(
            "  confidence: "
            f"actual={actual['confidence']:.6f} expected={expected['confidence']:.6f} "
            f"delta={actual['confidence'] - expected['confidence']:+.6f}"
        )

        for field_name in ("x", "y", "z", "w", "l", "h", "yaw"):
            actual_value = actual["bbox_3d"][field_name]
            expected_value = expected["bbox_3d"][field_name]
            print(
                f"  bbox_3d.{field_name}: "
                f"actual={actual_value:.6f} expected={expected_value:.6f} "
                f"delta={actual_value - expected_value:+.6f}"
            )

    def _print_detection_count_debug(self, actual_detections):
        print(
            "[g3dinference][debug] detection count mismatch: "
            f"actual={len(actual_detections)} expected={len(EXPECTED_DETECTIONS)}"
        )
        print("[g3dinference][debug] actual detections:")
        print(json.dumps(actual_detections, indent=2, ensure_ascii=True))
        print("[g3dinference][debug] expected detections:")
        print(json.dumps(EXPECTED_DETECTIONS, indent=2, ensure_ascii=True))

    def _print_all_detections_debug(self, actual_detections):
        print(
            "[g3dinference][debug] full detection dump: "
            f"actual={len(actual_detections)} expected={len(EXPECTED_DETECTIONS)}"
        )

        pair_count = min(len(actual_detections), len(EXPECTED_DETECTIONS))
        for index in range(pair_count):
            self._print_detection_debug(actual_detections[index], EXPECTED_DETECTIONS[index], index)

        if len(actual_detections) > pair_count:
            print("[g3dinference][debug] extra actual detections:")
            print(json.dumps(actual_detections[pair_count:], indent=2, ensure_ascii=True))

        if len(EXPECTED_DETECTIONS) > pair_count:
            print("[g3dinference][debug] missing expected detections:")
            print(json.dumps(EXPECTED_DETECTIONS[pair_count:], indent=2, ensure_ascii=True))

    def _assert_detection_matches(self, actual, expected, index):
        label_mismatch = actual["label_id"] != expected["label_id"]
        confidence_delta = abs(actual["confidence"] - expected["confidence"])
        bbox_mismatch = any(
            abs(actual["bbox_3d"][field_name] - expected["bbox_3d"][field_name]) > self.BOX_DELTA
            for field_name in ("x", "y", "z", "w", "l", "h", "yaw")
        )

        if label_mismatch or confidence_delta > self.CONFIDENCE_DELTA or bbox_mismatch:
            self._print_detection_debug(actual, expected, index)

        self.assertEqual(actual["label_id"], expected["label_id"], f"label_id mismatch for object {index}")
        self.assertAlmostEqual(
            actual["confidence"], expected["confidence"], delta=self.CONFIDENCE_DELTA,
            msg=f"confidence mismatch for object {index}"
        )

        for field_name in ("x", "y", "z", "w", "l", "h", "yaw"):
            self.assertAlmostEqual(
                actual["bbox_3d"][field_name], expected["bbox_3d"][field_name], delta=self.BOX_DELTA,
                msg=f"bbox_3d.{field_name} mismatch for object {index}"
            )

    def _assert_detections_match(self, payload):
        actual_detections = self._extract_detected_objects(payload)
        self._print_all_detections_debug(actual_detections)
        if len(actual_detections) != len(EXPECTED_DETECTIONS):
            self._print_detection_count_debug(actual_detections)
        self.assertEqual(
            len(actual_detections), len(EXPECTED_DETECTIONS),
            f"Expected {len(EXPECTED_DETECTIONS)} objects, got {len(actual_detections)}"
        )

        for index, (actual, expected) in enumerate(zip(actual_detections, EXPECTED_DETECTIONS)):
            self._assert_detection_matches(actual, expected, index)

    def test_g3dinference_pointpillars_pipeline(self):
        element = Gst.ElementFactory.make("g3dinference", None)
        if element is None:
            self.skipTest("g3dinference element not available")

        if not os.path.exists(self.pc_file):
            self.skipTest(f"Point cloud file not found: {self.pc_file}")

        pipeline = (
            f'multifilesrc location="{self.pc_pattern}" start-index={self.pc_index} stop-index={self.pc_index} '
            f'caps=application/octet-stream ! '
            f'g3dlidarparse ! '
            f'g3dinference config="{self.config_file}" device=CPU score-threshold=0 ! '
            f'gvametaconvert add-tensor-data=true format=json json-indent=2 ! '
            f'gvametapublish file-format=2 file-path="{self.test_output}" ! '
            f'fakesink'
        )

        exceptions = self._run_pipeline(pipeline)

        self.assertEqual(len(exceptions), 0, f"Pipeline should run without errors: {exceptions}")
        self.assertTrue(os.path.exists(self.test_output), "Output JSON file was not created")

        with open(self.test_output, "r", encoding="utf-8") as handle:
            content = handle.read().strip()
            self.assertTrue(content, "Output JSON file is empty")
            payload = json.loads(content)

        self._assert_detections_match(payload)

        serialized = json.dumps(payload)
        self.assertIn("bbox_3d", serialized)
        self.assertIn("lidar", serialized)
        for obj in payload["objects"]:
            self.assertEqual(obj.get("modality"), "lidar")

    def test_g3dinference_empty_point_cloud_pipeline(self):
        element = Gst.ElementFactory.make("g3dinference", None)
        if element is None:
            self.skipTest("g3dinference element not available")

        empty_pc_file = self._write_bin_file("empty.bin", [])
        output_path = os.path.join(self.test_dir, "empty_point_cloud_output.json")

        exceptions = self._run_pipeline(self._build_filesrc_pipeline(empty_pc_file, self.config_file, output_path))

        self.assertEqual(len(exceptions), 0, f"Empty point cloud pipeline should complete without errors: {exceptions}")

        if not os.path.exists(output_path):
            return

        with open(output_path, "r", encoding="utf-8") as handle:
            content = handle.read().strip()
            if not content:
                return
            payload = json.loads(content)

        self.assertEqual(payload.get("objects", []), [], "Empty point cloud should not produce detections")

    def test_g3dinference_mismatched_lidar_point_count_pipeline(self):
        element = Gst.ElementFactory.make("g3dinference", None)
        if element is None:
            self.skipTest("g3dinference element not available")

        payload_bytes = struct.pack("4f", 1.0, 2.0, 3.0, 4.0)

        exceptions = self._run_lidar_appsrc_pipeline(payload_bytes, lidar_point_count=2, config_path=self.config_file)

        formatted_exceptions = [self._format_pipeline_exception(exception) for exception in exceptions]
        self.assertNotEqual(len(formatted_exceptions), 0, "Pipeline was expected to fail")
        joined = "\n".join(formatted_exceptions)
        self.assertTrue(
            "Input payload size does not match LidarMeta point count" in joined
            or "Internal data stream error" in joined,
            f"Expected payload mismatch failure in pipeline errors:\n{joined}",
        )

    def test_g3dinference_missing_config_property_pipeline(self):
        element = Gst.ElementFactory.make("g3dinference", None)
        if element is None:
            self.skipTest("g3dinference element not available")

        if not os.path.exists(self.pc_file):
            self.skipTest(f"Point cloud file not found: {self.pc_file}")

        exceptions = self._run_pipeline(self._build_filesrc_pipeline(self.pc_file))

        formatted_exceptions = [self._format_pipeline_exception(exception) for exception in exceptions]
        self.assertNotEqual(len(formatted_exceptions), 0, "Pipeline was expected to fail")
        joined = "\n".join(formatted_exceptions)
        self.assertTrue(
            "Property 'config' is required" in joined or "Pipeline failed to start" in joined,
            f"Expected missing-config failure in pipeline errors:\n{joined}",
        )

    def test_g3dinference_flush_while_queue_full_does_not_error(self):
        element = Gst.ElementFactory.make("g3dinference", None)
        if element is None:
            self.skipTest("g3dinference element not available")

        self._assert_runtime_assets_exist()
        self._write_runtime_config()
        payload_bytes, point_count = self._read_point_cloud()

        gst_pipeline = Gst.parse_launch(
            'appsrc name=mysrc format=time caps=application/x-lidar ! '
            f'g3dinference name=infer config="{self.config_file}" device=CPU nireq=1 ! '
            'fakesink sync=true'
        )
        bus = gst_pipeline.get_bus()
        appsrc = gst_pipeline.get_by_name("mysrc")
        sinkpad = gst_pipeline.get_by_name("infer").get_static_pad("sink")

        try:
            self.assertNotEqual(gst_pipeline.set_state(Gst.State.PLAYING), Gst.StateChangeReturn.FAILURE)
            for index in range(8):
                appsrc.emit("push-buffer", self._make_lidar_buffer(payload_bytes, point_count, index * 10 * Gst.SECOND))
            time.sleep(2)

            self.assertTrue(sinkpad.send_event(Gst.Event.new_flush_start()))
            time.sleep(1)
            self.assertTrue(sinkpad.send_event(Gst.Event.new_flush_stop(True)))
            time.sleep(0.5)

            errors = self._pop_errors(bus)
        finally:
            gst_pipeline.set_state(Gst.State.NULL)

        self.assertEqual(errors, [], f"A flush must not post errors: {errors}")

    def test_g3dinference_serialized_event_keeps_buffer_order(self):
        element = Gst.ElementFactory.make("g3dinference", None)
        if element is None:
            self.skipTest("g3dinference element not available")

        self._assert_runtime_assets_exist()
        self._write_runtime_config()
        payload_bytes, point_count = self._read_point_cloud()
        frame_count = 4

        gst_pipeline = Gst.parse_launch(
            'appsrc name=mysrc format=time caps=application/x-lidar ! '
            f'g3dinference config="{self.config_file}" device=CPU nireq={frame_count} ! '
            'fakesink name=sink sync=false'
        )
        bus = gst_pipeline.get_bus()
        appsrc = gst_pipeline.get_by_name("mysrc")
        arrivals = []

        def on_probe(_pad, info):
            if info.type & Gst.PadProbeType.BUFFER:
                arrivals.append("buffer")
            elif info.get_event().has_name("g3dinference-test-marker"):
                arrivals.append("marker")
            return Gst.PadProbeReturn.OK

        gst_pipeline.get_by_name("sink").get_static_pad("sink").add_probe(
            Gst.PadProbeType.BUFFER | Gst.PadProbeType.EVENT_DOWNSTREAM, on_probe
        )

        try:
            self.assertNotEqual(gst_pipeline.set_state(Gst.State.PLAYING), Gst.StateChangeReturn.FAILURE)
            for index in range(frame_count):
                appsrc.emit("push-buffer", self._make_lidar_buffer(payload_bytes, point_count, index * Gst.SECOND))
            marker = Gst.Event.new_custom(
                Gst.EventType.CUSTOM_DOWNSTREAM, Gst.Structure.new_empty("g3dinference-test-marker")
            )
            self.assertTrue(appsrc.send_event(marker))
            appsrc.emit("end-of-stream")

            msg = bus.timed_pop_filtered(10 * Gst.SECOND, Gst.MessageType.ERROR | Gst.MessageType.EOS)
            self.assertIsNotNone(msg, "Pipeline did not finish")
            if msg.type == Gst.MessageType.ERROR:
                self.fail(f"Pipeline failed: {msg.parse_error()}")
        finally:
            gst_pipeline.set_state(Gst.State.NULL)

        self.assertEqual(arrivals, ["buffer"] * frame_count + ["marker"])


if __name__ == "__main__":
    unittest.main()
