# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================

import json
import math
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
SAMPLE_DIR = os.path.join(DLSTREAMER_ROOT, "samples", "gstreamer", "gst_launch", "g3dinference")
PREPARE_SCRIPT = os.path.join(SAMPLE_DIR, "g3dinference_prepare.sh")
# Keep the test offline-friendly by requiring pre-provisioned PointPillars assets by default.
# Set G3DINFERENCE_ALLOW_DOWNLOAD=1 only for explicit local validation that permits fetching sources.
ALLOW_POINTPILLARS_DOWNLOAD = os.environ.get("G3DINFERENCE_ALLOW_DOWNLOAD", "").lower() in ("1", "true", "yes")
# Captured on CPU from the model exported by g3dinference_prepare.sh (openvino_contrib
# 3484ce51, demo_data/test/000002.bin) with score-threshold=0; the model drops scores below 0.1.
EXPECTED_DETECTIONS = [
    {"label_id": 2, "confidence": 0.954, "bbox_3d": {"x": 10.408676147460938, "y": -4.836440563201904, "z": -0.7760546803474426, "w": 1.6968616247177124, "l": 4.5623459815979, "h": 1.5197525024414062, "yaw": 1.59620201587677}},
    {"label_id": 2, "confidence": 0.937, "bbox_3d": {"x": 18.699487686157227, "y": 5.630266189575195, "z": -1.3281103372573853, "w": 1.5272432565689087, "l": 3.481670618057251, "h": 1.4229124784469604, "yaw": 0.04126258194446564}},
    {"label_id": 2, "confidence": 0.919, "bbox_3d": {"x": 47.778316497802734, "y": -3.9987833499908447, "z": -0.8098559379577637, "w": 1.5811182260513306, "l": 3.7480762004852295, "h": 1.496259331703186, "yaw": 0.9912064671516418}},
    {"label_id": 2, "confidence": 0.914, "bbox_3d": {"x": 28.958526611328125, "y": 5.41507625579834, "z": -1.3343944549560547, "w": 1.5312100648880005, "l": 3.497218132019043, "h": 1.5590643882751465, "yaw": 0.022601084783673286}},
    {"label_id": 2, "confidence": 0.898, "bbox_3d": {"x": 23.928695678710938, "y": 5.503968715667725, "z": -1.432275414466858, "w": 1.5503946542739868, "l": 3.7185678482055664, "h": 1.4466438293457031, "yaw": 0.023165659978985786}},
    {"label_id": 2, "confidence": 0.824, "bbox_3d": {"x": 5.655703544616699, "y": -4.861263751983643, "z": -0.7930029630661011, "w": 1.598022222518921, "l": 4.075830459594727, "h": 1.447173833847046, "yaw": 1.7153273820877075}},
    {"label_id": 2, "confidence": 0.537, "bbox_3d": {"x": 14.897302627563477, "y": 6.834905624389648, "z": -1.3827636241912842, "w": 1.5575793981552124, "l": 3.968918800354004, "h": 1.4349480867385864, "yaw": 1.5990248918533325}},
    {"label_id": 2, "confidence": 0.534, "bbox_3d": {"x": 56.114013671875, "y": -0.12031278014183044, "z": -1.1783373355865479, "w": 1.641495704650879, "l": 3.9062721729278564, "h": 1.4907898902893066, "yaw": -0.09515099227428436}},
    {"label_id": 2, "confidence": 0.518, "bbox_3d": {"x": 34.540611267089844, "y": 5.4781107902526855, "z": -1.4886425733566284, "w": 1.6789875030517578, "l": 4.137236595153809, "h": 1.4884260892868042, "yaw": -0.07305626571178436}},
    {"label_id": 2, "confidence": 0.441, "bbox_3d": {"x": 66.14612579345703, "y": 4.950318336486816, "z": -1.3258252143859863, "w": 1.5709697008132935, "l": 4.022019386291504, "h": 1.5320227146148682, "yaw": 0.09619422256946564}},
    {"label_id": 2, "confidence": 0.365, "bbox_3d": {"x": 42.244728088378906, "y": 5.550795555114746, "z": -1.3810497522354126, "w": 1.6420971155166626, "l": 4.0704851150512695, "h": 1.5752488374710083, "yaw": -0.012532277964055538}},
    {"label_id": 0, "confidence": 0.351, "bbox_3d": {"x": 23.905797958374023, "y": 9.099769592285156, "z": -1.37545907497406, "w": 0.6209381222724915, "l": 0.7520122528076172, "h": 1.6827969551086426, "yaw": -0.4493991434574127}},
    {"label_id": 2, "confidence": 0.326, "bbox_3d": {"x": 13.215999603271484, "y": -4.726899147033691, "z": -1.0350866317749023, "w": 1.6368935108184814, "l": 4.016376972198486, "h": 1.554935097694397, "yaw": 2.011470079421997}},
    {"label_id": 2, "confidence": 0.239, "bbox_3d": {"x": 12.621716499328613, "y": 6.889451026916504, "z": -1.5453906059265137, "w": 1.628001093864441, "l": 3.9908413887023926, "h": 1.5000998973846436, "yaw": -1.4195512533187866}},
    {"label_id": 2, "confidence": 0.183, "bbox_3d": {"x": 19.746383666992188, "y": -12.649947166442871, "z": -1.0210305452346802, "w": 1.5438789129257202, "l": 3.6867034435272217, "h": 1.4699634313583374, "yaw": -1.2902787923812866}},
    {"label_id": 2, "confidence": 0.172, "bbox_3d": {"x": 51.759765625, "y": 4.687180042266846, "z": -1.4433202743530273, "w": 1.6428238153457642, "l": 4.1614227294921875, "h": 1.5706886053085327, "yaw": -0.16619591414928436}},
    {"label_id": 0, "confidence": 0.172, "bbox_3d": {"x": 29.35580825805664, "y": 11.078514099121094, "z": 0.05086180567741394, "w": 0.6440990567207336, "l": 0.6826910376548767, "h": 1.942955493927002, "yaw": 1.5384782552719116}},
    {"label_id": 0, "confidence": 0.164, "bbox_3d": {"x": 8.51036548614502, "y": -5.516017913818359, "z": -0.16306519508361816, "w": 0.6640583872795105, "l": 0.8931183815002441, "h": 1.7691620588302612, "yaw": -1.5956224203109741}},
    {"label_id": 1, "confidence": 0.163, "bbox_3d": {"x": 12.886967658996582, "y": 5.558464050292969, "z": -1.388974666595459, "w": 0.6521689891815186, "l": 1.7045495510101318, "h": 1.7309406995773315, "yaw": -0.9819292426109314}},
    {"label_id": 0, "confidence": 0.162, "bbox_3d": {"x": 17.452760696411133, "y": -5.541950702667236, "z": -0.13307741284370422, "w": 0.8111421465873718, "l": 1.2194139957427979, "h": 1.908983826637268, "yaw": 0.10187049210071564}},
    {"label_id": 1, "confidence": 0.154, "bbox_3d": {"x": 17.498960494995117, "y": -5.354733467102051, "z": 0.03565672039985657, "w": 0.6687766313552856, "l": 1.3975532054901123, "h": 1.9507982730865479, "yaw": 1.6107436418533325}},
    {"label_id": 2, "confidence": 0.140, "bbox_3d": {"x": 58.48998260498047, "y": -1.906782627105713, "z": -1.3800976276397705, "w": 1.4723706245422363, "l": 4.164471626281738, "h": 1.5437439680099487, "yaw": -0.08355431258678436}},
    {"label_id": 2, "confidence": 0.138, "bbox_3d": {"x": 50.754058837890625, "y": -7.4561333656311035, "z": -0.7035009860992432, "w": 1.6588190793991089, "l": 3.9848175048828125, "h": 1.504088044166565, "yaw": -2.306148052215576}},
    {"label_id": 2, "confidence": 0.134, "bbox_3d": {"x": 48.327884674072266, "y": -18.06372833251953, "z": -0.25123047828674316, "w": 1.5710896253585815, "l": 3.7371115684509277, "h": 1.5005120038986206, "yaw": 3.1229798793792725}},
    {"label_id": 0, "confidence": 0.116, "bbox_3d": {"x": 7.77037239074707, "y": 5.467442989349365, "z": -0.27562499046325684, "w": 0.6307935118675232, "l": 1.0478695631027222, "h": 1.896557331085205, "yaw": -1.3535112142562866}},
    {"label_id": 0, "confidence": 0.107, "bbox_3d": {"x": 38.54166030883789, "y": 5.846909046173096, "z": 0.1286822408437729, "w": 0.7722985148429871, "l": 0.767386794090271, "h": 1.9723484516143799, "yaw": -0.011258169077336788}},
    {"label_id": 1, "confidence": 0.106, "bbox_3d": {"x": 19.548124313354492, "y": -11.301495552062988, "z": -1.3053467273712158, "w": 0.535151481628418, "l": 1.794795036315918, "h": 1.7055584192276, "yaw": -3.046008825302124}},
]


def ensure_pointpillars_assets():
    cache_dir = os.environ.get("POINTPILLARS_CACHE_DIR", os.path.join(SAMPLE_DIR, ".pointpillars"))
    if os.path.exists(os.path.join(cache_dir, "config", "pointpillars_ov_config.json")):
        return cache_dir

    if not ALLOW_POINTPILLARS_DOWNLOAD:
        raise unittest.SkipTest(
            f"PointPillars assets are not prepared in {cache_dir}. Run {PREPARE_SCRIPT}, set POINTPILLARS_CACHE_DIR "
            "to its cache directory, or set G3DINFERENCE_ALLOW_DOWNLOAD=1 to prepare them at test time."
        )

    if "POINTPILLARS_CACHE_DIR" not in os.environ:
        cache_dir = os.path.join(tempfile.gettempdir(), "g3dinference_pointpillars_cache")
    try:
        subprocess.run(
            ["bash", PREPARE_SCRIPT],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            env=dict(os.environ, POINTPILLARS_CACHE_DIR=cache_dir),
        )
    except subprocess.CalledProcessError as error:
        raise unittest.SkipTest(f"Failed to prepare PointPillars assets: {error.stdout.strip()}") from error

    return cache_dir


def field_delta(actual, expected, field_name):
    delta = actual["bbox_3d"][field_name] - expected["bbox_3d"][field_name]
    return abs(math.remainder(delta, 2 * math.pi)) if field_name == "yaw" else abs(delta)


def match_detections(actual_detections):
    remaining = list(actual_detections)
    matched = []
    for expected in EXPECTED_DETECTIONS:
        candidates = [a for a in remaining if a["label_id"] == expected["label_id"]] or remaining
        nearest = min(
            candidates,
            key=lambda a, e=expected["bbox_3d"]: math.hypot(a["bbox_3d"]["x"] - e["x"], a["bbox_3d"]["y"] - e["y"]),
        )
        remaining.remove(nearest)
        matched.append(nearest)
    return matched


SKIP_ON_WINDOWS = unittest.skipIf(sys.platform == "win32", "PointPillars extension build and libdlstreamer_gst_meta.so are Linux-only")


@SKIP_ON_WINDOWS
class TestG3DInference(unittest.TestCase):
    BOX_DELTA = 1e-2
    CONFIDENCE_DELTA = 2e-2

    @classmethod
    def setUpClass(cls):
        cls.cache_dir = ensure_pointpillars_assets()
        cls._lidar_meta_lib = ctypes.CDLL("libdlstreamer_gst_meta.so")
        cls._lidar_meta_lib.add_lidar_meta.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_size_t, ctypes.c_uint64,
                                                       ctypes.c_uint]
        cls._lidar_meta_lib.add_lidar_meta.restype = ctypes.c_void_p

    def setUp(self):
        self.test_dir = tempfile.mkdtemp(prefix="g3dinference_test_")
        self.test_output = os.path.join(self.test_dir, "g3dinference_output.json")
        self.pc_file = os.path.join(self.cache_dir, "data", "000002.bin")
        self.pc_index = int(os.path.splitext(os.path.basename(self.pc_file))[0])
        self.pc_pattern = os.path.join(os.path.dirname(self.pc_file), "%06d.bin")
        self.prepared_config = os.path.join(self.cache_dir, "config", "pointpillars_ov_config.json")
        self.config_file = os.path.join(self.test_dir, "pointpillars_ov_config.json")

    def tearDown(self):
        shutil.rmtree(self.test_dir, ignore_errors=True)

    def _write_bin_file(self, file_name, float_values):
        file_path = os.path.join(self.test_dir, file_name)
        with open(file_path, "wb") as handle:
            if float_values:
                handle.write(struct.pack(f"{len(float_values)}f", *float_values))
        return file_path

    def _write_runtime_config(self):
        shutil.copy(self.prepared_config, self.config_file)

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
        with open(self.prepared_config, "r", encoding="utf-8") as handle:
            config = json.load(handle)
        for key in ("model", "extension_lib"):
            if not os.path.exists(config[key]):
                self.skipTest(f"PointPillars {key} not found: {config[key]}")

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
            field_delta(actual, expected, field_name) > self.BOX_DELTA
            for field_name in ("x", "y", "z", "w", "l", "h", "yaw")
        )

        if label_mismatch or confidence_delta > self.CONFIDENCE_DELTA or bbox_mismatch:
            self._print_detection_debug(actual, expected, index)

        self.assertEqual(actual["label_id"], expected["label_id"], f"label_id mismatch for object {index}")
        self.assertLessEqual(confidence_delta, self.CONFIDENCE_DELTA, f"confidence mismatch for object {index}")

        for field_name in ("x", "y", "z", "w", "l", "h", "yaw"):
            self.assertLessEqual(
                field_delta(actual, expected, field_name), self.BOX_DELTA,
                f"bbox_3d.{field_name} mismatch for object {index}"
            )

    def _assert_detections_match(self, payload):
        actual_detections = self._extract_detected_objects(payload)
        if len(actual_detections) != len(EXPECTED_DETECTIONS):
            self._print_detection_count_debug(actual_detections)
        self.assertEqual(
            len(actual_detections), len(EXPECTED_DETECTIONS),
            f"Expected {len(EXPECTED_DETECTIONS)} objects, got {len(actual_detections)}"
        )

        matched = match_detections(actual_detections)
        self._print_all_detections_debug(matched)
        for index, (actual, expected) in enumerate(zip(matched, EXPECTED_DETECTIONS)):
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

    def test_g3dinference_legacy_config_rejected(self):
        element = Gst.ElementFactory.make("g3dinference", None)
        if element is None:
            self.skipTest("g3dinference element not available")

        legacy_config = os.path.join(self.test_dir, "legacy_config.json")
        with open(legacy_config, "w", encoding="utf-8") as handle:
            json.dump(
                {"extension_lib": "ext.so", "voxel_model": "a.xml", "nn_model": "b.xml", "postproc_model": "c.xml"},
                handle,
            )

        exceptions = self._run_pipeline(self._build_filesrc_pipeline(self.pc_file, legacy_config))

        joined = "\n".join(self._format_pipeline_exception(exception) for exception in exceptions)
        self.assertIn("uses the removed 'voxel_model' entry", joined)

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
