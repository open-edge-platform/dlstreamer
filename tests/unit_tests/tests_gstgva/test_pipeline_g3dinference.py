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

import gi
gi.require_version("Gst", "1.0")
gi.require_version("GLib", "2.0")
from gi.repository import GLib, Gst  # pylint: disable=no-name-in-module, wrong-import-position

Gst.init([])

SCRIPT_DIR = os.path.dirname(os.path.realpath(__file__))
DLSTREAMER_ROOT = os.path.abspath(os.path.join(SCRIPT_DIR, "..", "..", ".."))
OPENVINO_CONTRIB_URL = "https://github.com/openvinotoolkit/openvino_contrib.git"
POINTPILLARS_OPENVINO_CONTRIB_REVISION = "f3c621350f93a31a08c7657fe75120e3038d15eb"
# Keep the test offline-friendly by requiring pre-provisioned PointPillars assets by default.
# Set G3DINFERENCE_ALLOW_DOWNLOAD=1 only for explicit local validation that permits fetching sources.
ALLOW_POINTPILLARS_DOWNLOAD = os.environ.get("G3DINFERENCE_ALLOW_DOWNLOAD", "").lower() in ("1", "true", "yes")
# Expected detections were captured from the openvino_contrib PointPillars assets at
# revision f3c621350f93a31a08c7657fe75120e3038d15eb using demo_data/test/000002.bin.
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


def ensure_pointpillars_root():
    """Resolve PointPillars assets from the environment or an existing checkout, with optional download fallback."""
    env_root = os.environ.get("POINTPILLARS_ROOT")
    if env_root:
        if not os.path.isdir(env_root):
            raise unittest.SkipTest(f"POINTPILLARS_ROOT does not exist: {env_root}")
        return env_root

    sibling_root = os.path.join(DLSTREAMER_ROOT, "..", "openvino_contrib", "modules", "3d", "pointPillars")
    if os.path.isdir(sibling_root):
        return sibling_root

    if not ALLOW_POINTPILLARS_DOWNLOAD:
        raise unittest.SkipTest(
            "PointPillars sources are not available locally. Set POINTPILLARS_ROOT, provide a sibling "
            "openvino_contrib checkout, or set G3DINFERENCE_ALLOW_DOWNLOAD=1 to enable test-time download."
        )

    cache_root = os.environ.get(
        "POINTPILLARS_CACHE_DIR",
        os.path.join(tempfile.gettempdir(), "g3dinference_pointpillars_cache"),
    )
    sparse_root = os.path.join(cache_root, "openvino_contrib")
    checkout_root = os.path.join(sparse_root, "modules", "3d", "pointPillars")

    git_bin = shutil.which("git")
    if git_bin is None:
        raise unittest.SkipTest("git is required to fetch openvino_contrib for PointPillars")

    os.makedirs(cache_root, exist_ok=True)

    try:
        if not os.path.isdir(os.path.join(sparse_root, ".git")):
            shutil.rmtree(sparse_root, ignore_errors=True)
            subprocess.run(
                [git_bin, "clone", "--filter=blob:none", "--sparse", OPENVINO_CONTRIB_URL, sparse_root],
                check=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
            )
        subprocess.run(
            [git_bin, "-C", sparse_root, "sparse-checkout", "set", "modules/3d/pointPillars"],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        subprocess.run(
            [git_bin, "-C", sparse_root, "fetch", "--depth", "1", "origin", POINTPILLARS_OPENVINO_CONTRIB_REVISION],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        subprocess.run(
            [git_bin, "-C", sparse_root, "checkout", POINTPILLARS_OPENVINO_CONTRIB_REVISION],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
    except subprocess.CalledProcessError as error:
        raise unittest.SkipTest(
            f"Failed to fetch openvino_contrib PointPillars sources: {error.stdout.strip()}"
        ) from error

    return checkout_root


def ensure_pointpillars_extension(pointpillars_root):
    ext_library = os.path.join(pointpillars_root, "ov_extensions", "build", "libov_pointpillars_extensions.so")
    if os.path.exists(ext_library):
        return ext_library

    build_script = os.path.join(pointpillars_root, "ov_extensions", "build.sh")
    if not os.path.exists(build_script):
        raise unittest.SkipTest(f"PointPillars build script not found: {build_script}")

    env = os.environ.copy()
    env["PATH"] = os.path.dirname(sys.executable) + os.pathsep + env.get("PATH", "")

    try:
        subprocess.run(
            ["bash", build_script],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            env=env,
        )
    except subprocess.CalledProcessError as error:
        raise unittest.SkipTest(
            f"Failed to build PointPillars extension: {error.stdout.strip()}"
        ) from error

    if not os.path.exists(ext_library):
        raise unittest.SkipTest(f"PointPillars extension library was not produced: {ext_library}")

    return ext_library


class TestG3DInference(unittest.TestCase):
    BOX_DELTA = 1e-2
    CONFIDENCE_DELTA = 2e-2

    @classmethod
    def setUpClass(cls):
        cls.pointpillars_root = ensure_pointpillars_root()
        cls.extension_lib = ensure_pointpillars_extension(cls.pointpillars_root)
        cls._lidar_meta_lib = ctypes.CDLL("libdlstreamer_gst_meta.so")
        cls._lidar_meta_lib.add_lidar_meta.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_size_t, ctypes.c_uint64,
                                                       ctypes.c_uint]
        cls._lidar_meta_lib.add_lidar_meta.restype = ctypes.c_void_p

    def setUp(self):
        self.test_dir = tempfile.mkdtemp(prefix="g3dinference_test_")
        self.test_output = os.path.join(self.test_dir, "g3dinference_output.json")
        self.pc_file = os.path.join(self.pointpillars_root, "pointpillars", "dataset", "demo_data", "test", "000002.bin")
        self.pc_index = int(os.path.splitext(os.path.basename(self.pc_file))[0])
        self.pc_pattern = os.path.join(os.path.dirname(self.pc_file), "%06d.bin")
        self.config_file = os.path.join(self.test_dir, "pointpillars_ov_config.json")
        self.extension_lib = self.__class__.extension_lib
        self.voxel_model = os.path.join(self.pointpillars_root, "pretrained", "pointpillars_ov_pillar_layer.xml")
        self.nn_model = os.path.join(self.pointpillars_root, "pretrained", "pointpillars_ov_nn.xml")
        self.postproc_model = os.path.join(self.pointpillars_root, "pretrained", "pointpillars_ov_postproc.xml")

    def tearDown(self):
        shutil.rmtree(self.test_dir, ignore_errors=True)

    def _write_bin_file(self, file_name, float_values):
        file_path = os.path.join(self.test_dir, file_name)
        with open(file_path, "wb") as handle:
            if float_values:
                handle.write(struct.pack(f"{len(float_values)}f", *float_values))
        return file_path

    def _write_runtime_config(self):
        config_payload = {
            "voxel_params": {
                "voxel_size": [0.16, 0.16, 4],
                "point_cloud_range": [0, -39.68, -3, 69.12, 39.68, 1],
                "max_num_points": 32,
                "max_voxels": 16000,
            },
            "extension_lib": self.extension_lib,
            "voxel_model": self.voxel_model,
            "nn_model": self.nn_model,
            "postproc_model": self.postproc_model,
        }

        with open(self.config_file, "w", encoding="utf-8") as handle:
            json.dump(config_payload, handle)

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

    def _assert_runtime_assets_exist(self):
        if not os.path.exists(self.extension_lib):
            self.skipTest(f"PointPillars extension library not found: {self.extension_lib}")
        if not os.path.exists(self.voxel_model):
            self.skipTest(f"PointPillars voxel model not found: {self.voxel_model}")
        if not os.path.exists(self.nn_model):
            self.skipTest(f"PointPillars NN model not found: {self.nn_model}")
        if not os.path.exists(self.postproc_model):
            self.skipTest(f"PointPillars postproc model not found: {self.postproc_model}")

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
        self._assert_runtime_assets_exist()

        self._write_runtime_config()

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

        self._assert_runtime_assets_exist()
        self._write_runtime_config()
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

        self._assert_runtime_assets_exist()
        self._write_runtime_config()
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
