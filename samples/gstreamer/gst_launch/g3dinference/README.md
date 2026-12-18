# PointPillars Inference with g3dinference

This sample runs LiDAR 3D object detection with `g3dlidarparse` and `g3dinference` on a KITTI point cloud, using the PointPillars model from openvino_contrib's [`modules/3d/pointPillars`](https://github.com/openvinotoolkit/openvino_contrib/tree/master/modules/3d/pointPillars).

The sample has three scripts:

- `g3dinference_prepare_model.sh <openvino-version>` prepares `pointpillars_ov_model_<openvino-version>/`. It:
  - builds the custom-op extension `pp_extension.so` against that OpenVINO release;
  - downloads the pretrained checkpoint and exports the PointPillars IR, with voxelization and post-processing embedded in the graph;
  - writes the element's `pointpillars_ov_config.json`.
- `g3dinference_prepare_data.sh` downloads the KITTI demo frame `000002` into `pointpillars_demo_data/`.
- `g3dinference.sh` runs the pipeline.

## Prerequisites

- For `g3dinference_prepare_model.sh`: `apt-get install git curl g++ python3-venv`, and Python 3.11 or later. The script installs CPU PyTorch, NumPy and `openvino` into a temporary Python virtual environment of its own.
- A DL Streamer build with `g3dlidarparse`, `g3dinference`, `gvametaconvert` and `gvametapublish`.

## Prepare

```bash
./g3dinference_prepare_model.sh <openvino-version>
./g3dinference_prepare_data.sh
```

Pass the full OpenVINO version of the DL Streamer release that will run the pipeline, on the host or in its container. The extension only loads into the OpenVINO release it was built against, so a model directory prepared for 2026.5.0 does not work with 2026.5.1 or 2026.6.0. The script needs no DL Streamer or OpenVINO environment: it builds the extension against the `openvino` wheel of that version. For a DL Streamer built on an OpenVINO nightly, pass the matching pre-release wheel version, for example `2026.5.0.dev20261030`, with `PIP_EXTRA_INDEX_URL=https://storage.openvinotoolkit.org/simple/wheels/nightly`.

The model script checks out a fixed commit of [openvinotoolkit/openvino_contrib](https://github.com/openvinotoolkit/openvino_contrib) (override it with `OPENVINO_CONTRIB_URL` and `OPENVINO_CONTRIB_REF`, or use an existing checkout with `POINTPILLARS_ROOT`). The pretrained checkpoint and the demo frame are no longer in that commit, and are downloaded from its parent.

The two scripts write only what the pipeline needs, next to themselves:

```text
pointpillars_ov_model_<openvino-version>/
  pointpillars_ov_config.json   the element's config=, with paths relative to itself
  pointpillars.xml, .bin        the PointPillars IR
  pp_extension.so               the custom-op extension
  gpu_kernels/                  pp_custom_gpu_kernels.xml and its OpenCL kernels
pointpillars_demo_data/
  000002.bin                    the point cloud, float32 [x, y, z, intensity]
  000002.png, 000002.txt        the camera image and KITTI calibration, used by the g3dobjectfuser sample
```

The virtual environment, the sources, the checkpoint and the build tree are temporary and removed at the end. Both directories can be moved anywhere. A script does nothing if its directory already exists; remove the directory to prepare it again.

The point cloud range, the capacities (300000 points, 256 detections), the score threshold (0.1) and the NMS threshold are fixed when the model is exported, from `ov_config.toml` in openvino_contrib. The element's `score-threshold` filters on top of that. See [Custom Detection Range](#custom-detection-range).

## Custom Detection Range

`g3dinference` detects objects only inside the point cloud range the model was exported with. The range cannot be changed at run time; to use another range, edit `ov_config.toml` and export the model again.

### Edit ov_config.toml

Check out the PointPillars module at the commit set as `OPENVINO_CONTRIB_REF` in `g3dinference_prepare_model.sh`:

```bash
git clone --filter=blob:none --sparse https://github.com/openvinotoolkit/openvino_contrib.git
cd openvino_contrib
git sparse-checkout set modules/3d/pointPillars
git checkout <OPENVINO_CONTRIB_REF>
```

Edit the parameters in `modules/3d/pointPillars/ov_config.toml` as needed:

| Parameter | Description |
|---|---|
| `point_cloud_range` | The point cloud region, as `[min_x, min_y, min_z, max_x, max_y, max_z]` |
| `max_pillars` | Maximum number of non-empty pillars processed per frame. Default: 16000 |
| `max_points` | Should be larger than the number of points in a frame. Default: 300000 |
| `score_threshold`, `nms_threshold` | Score threshold and NMS threshold built into the model. The element's `score-threshold` can only raise the score threshold |

Notes:

1. `point_cloud_range` is in meters. The length on x and y (max − min) must be a **multiple of 1.28 m**, or the export fails. The length on z must equal the z value of `voxel_size` in `ov_config.toml` (4 m by default).
2. Pillars beyond `max_pillars` are **dropped silently**. Which pillars are dropped depends on the order in which the LiDAR outputs its points. Points beyond `max_points` are truncated.

Examples:

| Scenario | `point_cloud_range` | Coverage | Description |
|---|---|---|---|
| Default | `[0.0, -39.68, -3.0, 69.12, 39.68, 1.0]` | 69 m ahead, 40 m to each side | Same as the training data range |
| Narrow (short range) | `[0.0, -20.48, -3.0, 40.96, 20.48, 1.0]` | 41 m ahead, 20 m to each side | Narrow front field of view |
| Wide (long range) | `[0.0, -40.96, -3.0, 81.92, 40.96, 1.0]` | 82 m ahead, 41 m to each side | Wide front field of view |
| 360° | `[-40.96, -40.96, -3.0, 40.96, 40.96, 1.0]` | 41 m in every direction | All around the vehicle |

Adjust `max_pillars` up or down for each scenario as appropriate.

### Export

```bash
POINTPILLARS_ROOT=<openvino_contrib>/modules/3d/pointPillars \
POINTPILLARS_MODEL_DIR=$PWD/pointpillars_custom_range \
  ./g3dinference_prepare_model.sh <openvino-version>
```

Do not start the directory name with `pointpillars_ov_model_`: `g3dinference.sh` and the g3dobjectfuser sample use the most recent `pointpillars_ov_model_*` directory by default, and would pick up the custom model. The script does nothing if the directory already exists, so use a new directory for each range.

### Run

```bash
POINTPILLARS_CONFIG=pointpillars_custom_range/pointpillars_ov_config.json ./g3dinference.sh
```

In your own pipeline, set `config` of `g3dinference` to that file. Nothing else changes.

### Impact on performance and accuracy

**Performance**: compute and device memory grow roughly with two things: the grid area (the area of the range) and `max_pillars`.

- **Smaller range**: noticeably faster, uses less memory.
- **Larger range**: slower, uses more device memory.

**Accuracy**: the model was trained on KITTI. Its labels cover only 0 to 69 m in front of the vehicle and ±40 m to the sides, with the LiDAR about 1.73 m above the ground.

- **Inside the training range**: not affected by the range setting.
- **Outside the training range**:
  - Objects are still detected, with accurate positions and sizes.
  - More objects are missed.
  - The heading of objects behind the vehicle is unreliable.
- **With a different LiDAR mounting height or LiDAR model than KITTI**, accuracy may also drop. Validate on data from the target setup, and fine-tune the model if needed.

## Run

```bash
./g3dinference.sh [SOURCE] [DEVICE] [OUTPUT_JSON] [SCORE_THRESHOLD]
```

| Argument        | Default                              | Notes |
|-----------------|--------------------------------------|-------|
| SOURCE          | `pointpillars_demo_data/000002.bin`  | A `multifilesrc` pattern, or a numerically named frame file |
| DEVICE          | `CPU`                                | `CPU`, `GPU`, `GPU.<id>` |
| OUTPUT_JSON     | `g3dinference_output.json`           | |
| SCORE_THRESHOLD | `0.7`                                | |

The script uses the most recent `pointpillars_ov_model_*/pointpillars_ov_config.json`; set `POINTPILLARS_CONFIG` to use another one. Run it with `--help` for the other options.

The pipeline is:

```bash
gst-launch-1.0 -e \
	multifilesrc location="pointpillars_demo_data/%06d.bin" start-index=2 stop-index=2 caps=application/octet-stream ! \
	g3dlidarparse ! \
	g3dinference config="pointpillars_ov_model_<openvino-version>/pointpillars_ov_config.json" device=CPU score-threshold=0.7 ! \
	gvametaconvert format=json json-indent=2 ! \
	gvametapublish file-format=2 file-path="g3dinference_output.json" ! \
	fakesink
```

`g3dlidarparse` converts the raw point cloud into `application/x-lidar` with `LidarMeta`. `g3dinference` runs PointPillars and attaches the 3D detections as metadata, which `gvametaconvert` and `gvametapublish` write to JSON. Use `multifilesrc` even for a single frame, because `filesrc` may split the input into block-sized chunks.

## Validation

This sample was validated with:

- Model: PointPillars from openvino_contrib `3484ce51`, prepared for OpenVINO 2026.5.0
- Input: KITTI demo frame `000002.bin`
- Devices: CPU, GPU (Intel Arc Pro B60)

## See Also

- [g3dinference element documentation](../../../../docs/user-guide/elements/g3dinference.md)
- [g3dobjectfuser sample](../g3dobjectfuser/README.md)
- [Elements overview](../../../../docs/user-guide/elements/elements.md)
