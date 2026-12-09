# PointPillars Inference with g3dinference

This sample demonstrates a complete LiDAR-only 3D detection pipeline based on `g3dlidarparse` and `g3dinference`.

The sample is split into two scripts:

- `g3dinference_prepare.sh` checks the PointPillars assets you provide (OpenVINO IR files and the extension library `libov_pointpillars_extensions.so`), optionally copies a sample frame, and generates a runtime JSON config with absolute paths. It does not download or build anything.
- `g3dinference.sh` only runs the pipeline and expects the prepared config to already exist.

## Pipeline

The default pipeline is:

```bash
gst-launch-1.0 -e \
	multifilesrc location=".../%06d.bin" start-index=2 stop-index=2 caps=application/octet-stream ! \
	g3dlidarparse ! \
	g3dinference config=".../pointpillars_ov_config.json" device=CPU score-threshold=0.7 ! \
	gvametaconvert format=json json-indent=2 ! \
	gvametapublish file-format=2 file-path=".../g3dinference_output.json" ! \
	fakesink
```

`g3dlidarparse` converts the raw point cloud into `application/x-lidar` with `LidarMeta`. `g3dinference` loads the PointPillars runtime from the generated JSON config, runs inference, and attaches metadata. `gvametaconvert` and `gvametapublish` serialize that metadata to JSON.
Use `multifilesrc` even for a single frame, because `filesrc` may split the input into block-sized chunks.
The `device` setting currently supports `CPU`, `GPU`, and `GPU.<id>`.
The `score-threshold` setting defaults to `0.7`; set it to `0` to keep all post-processing output unchanged.

## Prerequisites

You need:

- the PointPillars OpenVINO IR files `pointpillars_ov_pillar_layer.xml`, `pointpillars_ov_nn.xml`, `pointpillars_ov_nn.bin` and `pointpillars_ov_postproc.xml`, together with the OpenVINO extension library `libov_pointpillars_extensions.so` that registers their custom operations. They are not provided by the [model download scripts](../../../../scripts/download_models/README.md); you must supply a matching set yourself. The files have to match the config format described in the [g3dinference element documentation](../../../../docs/user-guide/elements/g3dinference.md) (`extension_lib`, `voxel_model`, `nn_model`, `postproc_model`). The newer PointPillars export in `openvino_contrib` (`ov_export.py`, `pp_extension.so`, `libpp_runtime.so`) produces a different layout and is not supported by this sample
- a point cloud to run on: a `.bin` file with `[x, y, z, intensity]` float32 points, named with digits (for example `000002.bin`)
- a DL Streamer build where `g3dlidarparse`, `g3dinference`, `gvametaconvert`, and `gvametapublish` are available
- `gst-launch-1.0` and `gst-inspect-1.0`

Quick checks:

```bash
gst-inspect-1.0 g3dlidarparse
gst-inspect-1.0 g3dinference
```

## Usage

Point the preparation script at your assets:

```bash
export POINTPILLARS_MODEL_DIR=/path/to/pointpillars/FP16
export POINTPILLARS_EXTENSION_LIB=/path/to/libov_pointpillars_extensions.so
export POINTPILLARS_DATA_DIR=/path/to/frames   # optional, contains 000002.bin
./g3dinference_prepare.sh
```

`POINTPILLARS_MODEL_DIR` defaults to `$MODELS_PATH/public/pointpillars/FP16`.

Run the sample after preparation. Without arguments it uses `.pointpillars/data/000002.bin` (copied from `POINTPILLARS_DATA_DIR`); pass the point cloud explicitly otherwise:

```bash
./g3dinference.sh
./g3dinference.sh /path/to/000002.bin
```

The optional `DEVICE` argument currently supports `CPU`, `GPU`, and `GPU.<id>`.

## Generated Files

By default the scripts use:

- generated config: `samples/gstreamer/gst_launch/g3dinference/.pointpillars/config/pointpillars_ov_config.json`
- copied sample data: `samples/gstreamer/gst_launch/g3dinference/.pointpillars/data/`
- JSON output: `samples/gstreamer/gst_launch/g3dinference/.pointpillars/g3dinference_output.json`

The generated config points to the extension library and to `pointpillars_ov_pillar_layer.xml`, `pointpillars_ov_nn.xml` and `pointpillars_ov_postproc.xml` in `POINTPILLARS_MODEL_DIR`. The cache directory can be changed with `POINTPILLARS_CACHE_DIR`.

## Notes

- `g3dinference_prepare.sh` writes a fresh runtime JSON config with absolute paths, so it does not depend on any upstream `pointpillars_ov_config.json` having usable paths on your machine.
- The preparation script fails with the name of the missing file if any of the IR files or the extension library is missing.

## Validation

This sample was validated with:

- Model: PointPillars (FP16)
- Input: a PointPillars demo point cloud `000002.bin`

## See Also

- [g3dinference element documentation](../../../../docs/user-guide/elements/g3dinference.md)
- [Elements overview](../../../../docs/user-guide/elements/elements.md)
