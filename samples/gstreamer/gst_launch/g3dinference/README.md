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
./g3dinference_prepare_model.sh 2026.5.0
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

The point cloud range, the capacities (300000 points, 256 detections), the score threshold (0.1) and the NMS threshold are fixed when the model is exported, from `ov_config.toml` in openvino_contrib. The element's `score-threshold` filters on top of that.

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
	g3dinference config="pointpillars_ov_model_2026.5.0/pointpillars_ov_config.json" device=CPU score-threshold=0.7 ! \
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
