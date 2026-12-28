<!--hide_directive
```{eval-rst}
.. meta::
   :description: Describes the g3dinference element, which runs PointPillars 3D object detection on LiDAR point clouds with OpenVINO™ and attaches 3D object-detection analytics metadata.
   :keywords: DL Streamer, g3dinference, PointPillars, 3D object detection, LiDAR, point cloud, OpenVINO™, inference, GstAnalytics3DODMtd, nireq
```
hide_directive-->

# g3dinference

Runs PointPillars 3D object detection on Light Detection and Ranging (LiDAR) point clouds. The element consumes `application/x-lidar` buffers produced by `g3dlidarparse`, executes a PointPillars inference pipeline with OpenVINO™, and attaches 3D object-detection analytics metadata for downstream consumers.

## Overview

The `g3dinference` element is intended for LiDAR-only 3D detection pipelines where raw point clouds have already been parsed into a dense float buffer and annotated with `LidarMeta`.

Key operations:

- **LiDAR metadata validation**: Requires `LidarMeta` on each input buffer and validates payload size against `lidar_point_count`
- **PointPillars inference**: Runs a single PointPillars OpenVINO™ model with voxelization, the network, and post-processing (score filter, box decoding, and Non-Maximum Suppression, i.e., NMS) embedded in the graph, entirely on `device`
- **3D detection metadata attachment**: Attaches one `GstAnalytics3DODMtd` per detection to the buffer's `GstAnalyticsRelationMeta`
- **Pipeline integration**: Preserves the LiDAR payload and metadata so downstream elements can combine point clouds, detections, and converted JSON output

## Properties

| Property | Type | Description | Default |
| -------- | ---- | ----------- | ------- |
| config | String | Path to the PointPillars JSON configuration file. Required. | null |
| device | String | OpenVINO™ device for the model. Currently `CPU`, `GPU`, and `GPU.<id>` are supported. | CPU |
| model-type | String | 3D detector model type. Currently only `pointpillars` is supported. | pointpillars |
| score-threshold | Float | Drops detections below this score. `0.0` keeps all model output; the model already drops detections below its own threshold (see [Model](#model)). Can be set while playing; it applies to buffers received after the change, so frames already in flight (up to `nireq`) keep the previous value. | 0.7 |
| nireq | Unsigned Integer | Number of inference requests processed concurrently. Sizes the worker pool *and*, when non-zero, is forwarded to OpenVINO™ as `PERFORMANCE_HINT_NUM_REQUESTS`. `0` derives the value from the compiled model. Range `0 - 1024`. See [Throughput and concurrency](#throughput-and-concurrency). | 0 |

## Configuration

The `config` property points to a JSON file with the paths to the model and its custom operations. Relative paths are resolved against the directory of the configuration file.

- `model`: Path to the PointPillars OpenVINO™ Intermediate Representation (IR) file (`.xml`). Required.
- `extension_lib`: Path to the OpenVINO™ extension library that implements the model's custom operations (`pp_extension.so`). Required.
- `gpu_kernels_config`: Path to the GPU custom-layer configuration (`pp_custom_gpu_kernels.xml`), passed to the GPU plugin as `CONFIG_FILE`. Required when `device` is `GPU` or `GPU.<id>`.

Example configuration:

```json
{
  "model": "pointpillars.xml",
  "extension_lib": "pp_extension.so",
  "gpu_kernels_config": "gpu_kernels/pp_custom_gpu_kernels.xml"
}
```

The [g3dinference sample](https://github.com/open-edge-platform/dlstreamer/tree/main/samples/gstreamer/gst_launch/g3dinference) prepares a directory with this file, the model, the extension, and the GPU kernels with `g3dinference_prepare_model.sh <openvino-version>`.

> [!NOTE]
> The configuration format changed. The element no longer runs separate voxelization, network, and post-processing models; a configuration with the `voxel_model`, `nn_model`, or `postproc_model` entries is rejected with an error. Prepare the model again with the sample script.

## Model

`g3dinference` runs the PointPillars model of openvino_contrib's [`modules/3d/pointPillars`](https://github.com/openvinotoolkit/openvino_contrib/tree/master/modules/3d/pointPillars), exported by its `ov_export.py --embed-custom-ops`. The extension library is built for one OpenVINO™ release and only loads into that release, so the model directory has to be prepared for the OpenVINO™ version of the Deep Learning Streamer (DL Streamer) that runs the pipeline.

At startup the element checks that the model has these inputs and outputs, and fails with the mismatch otherwise:

| Port | Name | Type | Shape | Content |
| ---- | ---- | ---- | ----- | ------- |
| Input | `points` | f32 | `[max_points, 4]` | `x, y, z, intensity` of each point; only the first `num_points` rows are read |
| Input | `num_points` | i32 | `[1]` | Number of valid points |
| Output | `detections` | f32 | `[max_detections, 9]` | One record per detection: `x, y, z, length, width, height, yaw, class_id, score`; `class_id` holds the bits of an int32; a record with `score == 0` ends the list |

`max_points` and `max_detections` are read from the model (300000 and 256 for the default export). A point cloud with more than `max_points` points is truncated, with a warning logged once.

The point cloud range, the capacities, the score threshold (0.1), and the NMS threshold are fixed when the model is exported, from openvino_contrib's `ov_config.toml`; change them there and export the model and build the extension again. `score-threshold` can only drop more detections. The model runs in f16; the element compiles it with `EXECUTION_MODE_HINT=ACCURACY` on every device to keep that precision.

## Throughput and Concurrency

`g3dinference` processes frames asynchronously. Each buffer is submitted to a pool of workers, and every worker owns a private inference request of the compiled model. Several frames are therefore in flight at once, instead of each frame running serially on the streaming thread.

The model is compiled with OpenVINO™'s `THROUGHPUT` performance hint so that the plugin opens several execution streams and the frames in flight execute concurrently. This is not configurable: the `LATENCY` hint would restrict the model to a single execution stream, which caps concurrency at one request and makes `nireq` almost meaningless.

`nireq` has two distinct effects, applied in this order at pipeline start:

1. **It is passed to OpenVINO™ as a compile-time hint.** When `nireq > 0`, `PERFORMANCE_HINT_NUM_REQUESTS` (`ov::hint::num_requests`) is added to the compile configuration, so the plugin sizes its execution streams to the worker pool instead of guessing from the device. With `nireq=0` the key is omitted.
2. **It sizes the worker pool.** Each worker owns one inference request, so the pool size is also the number of frames that may be in flight.

The compile configuration is:

| Compile key | CPU | GPU |
| ----------- | --- | --- |
| `PERFORMANCE_HINT` | `THROUGHPUT` | `THROUGHPUT` |
| `EXECUTION_MODE_HINT` | `ACCURACY` | `ACCURACY` |
| `PERFORMANCE_HINT_NUM_REQUESTS` | `nireq` (if > 0) | `nireq` (if > 0) |
| `ENABLE_CPU_PINNING` | `false` | not set |
| `CONFIG_FILE` | not set | `gpu_kernels_config` |
| `ALLOW_AUTO_BATCHING` | not set | `false` |

`ALLOW_AUTO_BATCHING=false` keeps the GPU plugin from batching the model under the `THROUGHPUT` hint, which the fixed-shape custom operations do not support.

Note that `PERFORMANCE_HINT_NUM_REQUESTS` is a *hint*, not an allocation request: the plugin remains free to pick a different stream count, and the element does not read the value back.

### How `nireq` Sizes the Pool

- `nireq=0` (default) queries `OPTIMAL_NUMBER_OF_INFER_REQUESTS` on the compiled model. If the query fails, the element logs a warning and falls back to a single request.
- `nireq=1` keeps one frame in flight, which is equivalent to fully serial processing.
- Higher values keep the device busier at the cost of more memory and more concurrent work.

The submission queue is bounded at twice the resolved pool size: one queued frame per worker on top of the in-flight ones, so a worker finishing a frame always has the next one ready to start. Once the queue is full, the streaming thread blocks on submission until a worker frees a slot, which is what applies backpressure upstream instead of letting an unbounded backlog build up.

The resolved value is visible in the element's `GST_INFO` log line at startup (`Loaded PointPillars runtime with config=... device=... nireq=<resolved>`), which is the way to see what `nireq=0` actually settled on. Reading the property back returns the value that was set, not the resolved pool size.

```bash
gst-launch-1.0 multifilesrc location="lidar/%06d.bin" caps=application/octet-stream ! \
  g3dlidarparse ! \
  g3dinference config=pointpillars_ov_config.json device=GPU nireq=4 ! \
  fakesink
```

Concurrency does not change what the element outputs. Buffers are always pushed downstream in the order they arrived, and each buffer carries exactly the same detections it would have carried under serial processing. Raising `nireq` beyond the point where the device saturates stops improving throughput.

## Pipeline Examples

Use `multifilesrc` for LiDAR input, including single-frame runs, so each frame is delivered as one buffer instead of `filesrc` block fragments.

### Basic LiDAR Inference Pipeline

```bash
gst-launch-1.0 multifilesrc location="lidar/%06d.bin" start-index=0 caps=application/octet-stream ! \
  g3dlidarparse stride=1 frame-rate=5 ! \
  g3dinference config=pointpillars_ov_config.json device=CPU ! \
  fakesink
```

### Inference with JSON Export

```bash
gst-launch-1.0 multifilesrc location="lidar/%06d.bin" caps=application/octet-stream ! \
  g3dlidarparse ! \
  g3dinference config=pointpillars_ov_config.json device=GPU score-threshold=0.5 ! \
  gvametaconvert format=json json-indent=2 ! \
  gvametapublish file-format=2 file-path=pointpillars.json ! \
  fakesink
```

## Input/Output

- **Input Capability**: `application/x-lidar`
- **Output Capability**: `application/x-lidar`

The element operates in-place. It keeps the point cloud payload intact and appends inference results as metadata.

## Metadata

### Required Input Metadata

`g3dinference` expects `LidarMeta` attached by `g3dlidarparse`. It uses:

- `lidar_point_count`
- `frame_id`
- `stream_id`
- `exit_source_timestamp`

### Output Metadata

The element adds one `GstAnalytics3DODMtd` per detection to the buffer's `GstAnalyticsRelationMeta`. Each `GstAnalytics3DODMtd` carries:

- `x, y, z`: 3D bounding box center coordinates (metres, sensor/world frame)
- `length, width, height`: box extents (metres) along the box's own x, y, and z axes
- `yaw, pitch, roll`: orientation (radians). `yaw` is the counter-clockwise rotation about +z from the sensor's +x axis to the box's length axis. Only `yaw` is populated by PointPillars; `pitch` and `roll` are `0`.
- `class_id`: predicted class identifier
- `confidence`: detection score produced by the model
- `modality`: sensor modality, set to `GST_ANALYTICS_3D_SENSOR_LIDAR`

The model's `x, y, z` is the box center, and its `length`, `width`, and `height` are stored as they are. The model's `yaw` follows the PointPillars convention: the box is rotated by `-yaw`, so its length axis points along `(sin yaw, cos yaw)`; the stored `yaw` is therefore `pi/2 - yaw`, wrapped to `[-pi, pi)`.

When `gvametaconvert` converts these detections to JSON, each becomes a `bbox_3d` object with `x, y, z, l, w, h, yaw, pitch, roll`, plus `confidence`, `label_id`, and `modality` (`"lidar"`).

## Processing Pipeline

1. Validates that runtime initialization succeeded and `config` is present
2. Retrieves `LidarMeta` from the input buffer
3. Maps the LiDAR payload and verifies its size matches `lidar_point_count * 4 * sizeof(float)`
4. Submits the frame to the worker pool and accepts the next buffer without waiting for the result
5. On a worker thread, copies the point cloud into the model input and runs the model
6. Attaches one `GstAnalytics3DODMtd` per detection to the buffer's `GstAnalyticsRelationMeta`
7. Pushes the enriched LiDAR buffer downstream once every earlier frame has been pushed, preserving input order

Steps 1–3 run on the streaming thread, so malformed input still fails the pipeline immediately. Steps 5–7 run concurrently for up to `nireq` frames.

## Element Details (gst-inspect-1.0)

```text
Pad Templates:
  SINK template: 'sink'
    Availability: Always
    Capabilities:
      application/x-lidar

  SRC template: 'src'
    Availability: Always
    Capabilities:
      application/x-lidar

Element has no clocking capabilities.
Element has no URI handling capabilities.

Pads:
  SINK: 'sink'
    Pad Template: 'sink'
  SRC: 'src'
    Pad Template: 'src'

Element Properties:

  config              : Path to PointPillars OpenVINO JSON configuration
                        flags: readable, writable
                        String. Default: null

  device              : OpenVINO device for the model. Supported values: CPU, GPU, GPU.<id>
                        flags: readable, writable
                        String. Default: "CPU"

  model-type          : 3D detector model type
                        flags: readable, writable
                        String. Default: "pointpillars"

  name                : The name of the object
                        flags: readable, writable
                        String. Default: "g3dinference0"

  nireq               : Number of inference requests processed concurrently. Frames are kept in flight across this many requests while output order is preserved. 0 derives the value from the compiled network
                        flags: readable, writable
                        Unsigned Integer. Range: 0 - 1024 Default: 0

  parent              : The parent of the object
                        flags: readable, writable
                        Object of type "GstObject"

  qos                 : Handle Quality-of-Service events
                        flags: readable, writable
                        Boolean. Default: false

  score-threshold     : Drop detections below this score (0 keeps all model output). Setting it while playing applies from the next buffer
                        flags: readable, writable, changeable in NULL, READY, PAUSED or PLAYING state
                        Float. Range:               0 - 1
                        Default:               0.7
```
