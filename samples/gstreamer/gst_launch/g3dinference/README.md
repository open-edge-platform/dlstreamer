# PointPillars Inference with g3dinference

This sample demonstrates a complete LiDAR-only 3D detection pipeline based on `g3dlidarparse` and `g3dinference`.

The sample is split into two scripts:

- locate the PointPillars sources and sample data in `MODELS_PATH/public/pointpillars` (or `POINTPILLARS_ROOT`)
- copy the sample frame (`000002.*`) from `demo_data/`
- check that the PointPillars OpenVINO IR files are present in `MODELS_PATH/public/pointpillars/FP16`
- build the required OpenVINO extension library `libov_pointpillars_extensions.so`
- generate a runtime JSON config with absolute paths to the extension and IR files

`g3dinference_prepare.sh` handles the preparation steps above.

`g3dinference.sh` only runs the pipeline and expects the prepared config to already exist.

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

- the PointPillars assets under `$MODELS_PATH/public/pointpillars/`. They are not provided by the [model download scripts](../../../../scripts/download_models/README.md); provide them yourself, in this layout:

  ```
  FP16/             pointpillars_ov_pillar_layer.xml, pointpillars_ov_nn.xml, pointpillars_ov_nn.bin, pointpillars_ov_postproc.xml
  ov_extensions/    extension sources with build.sh
  demo_data/        000002.bin, 000002.png, 000002.txt
  ```
- a DL Streamer build where `g3dlidarparse`, `g3dinference`, `gvametaconvert`, and `gvametapublish` are available
- `gst-launch-1.0` and `gst-inspect-1.0`
- `cmake`, `make`, and a C++ compiler
- a Python interpreter with the `openvino` package installed, because the PointPillars extension build script resolves OpenVINO through Python

Quick checks:

```bash
gst-inspect-1.0 g3dlidarparse
gst-inspect-1.0 g3dinference
python3 -c "import openvino"
```

## Usage

Prepare everything:

```bash
./g3dinference_prepare.sh
```

Run the default single-frame sample after preparation:

```bash
./g3dinference.sh
```

The optional `DEVICE` argument currently supports `CPU`, `GPU`, and `GPU.<id>`.


## Asset Locations

The preparation script takes the sample data and extension build script from `POINTPILLARS_ROOT` (default `MODELS_PATH/public/pointpillars`):

- sample frame `000002.*`: `POINTPILLARS_ROOT/demo_data/`
- OpenVINO extension build script: `POINTPILLARS_ROOT/ov_extensions/build.sh`
- built extension library `libov_pointpillars_extensions.so`: `POINTPILLARS_ROOT/ov_extensions/build/` (the build runs in place)

By default the script uses:

- models: `MODELS_PATH` if set, otherwise `../models` next to the `dlstreamer` repo
- sample data: `samples/gstreamer/gst_launch/g3dinference/.pointpillars/data/000002.bin`
- generated config: `samples/gstreamer/gst_launch/g3dinference/.pointpillars/config/pointpillars_ov_config.json`
- JSON output: `samples/gstreamer/gst_launch/g3dinference/.pointpillars/g3dinference_output.json`

The generated config points to:

- `libov_pointpillars_extensions.so` built from `POINTPILLARS_ROOT/ov_extensions`
- `pointpillars_ov_pillar_layer.xml`
- `pointpillars_ov_nn.xml`
- `pointpillars_ov_postproc.xml`

`POINTPILLARS_ROOT` defaults to `MODELS_PATH/public/pointpillars`; the IR directory can be overridden with `POINTPILLARS_MODEL_DIR` (default `MODELS_PATH/public/pointpillars/FP16`). The script does not fetch any sources and fails if something is missing.

## Notes

- `g3dinference_prepare.sh` uses `POINTPILLARS_ROOT` as the single source of truth for sample data and the extension build script.
- `g3dinference_prepare.sh` writes a fresh runtime JSON config with absolute paths, so it does not depend on the upstream `pointpillars_ov_config.json` having usable paths on your machine.
- The IR files are read from `MODELS_PATH/public/pointpillars/FP16`; the preparation script fails if any of them is missing.

## Validation

This sample was validated with:

- Model: PointPillars (FP16)
- Input: PointPillars demo point cloud `000002.bin`

## See Also

- [g3dinference element documentation](../../../../docs/user-guide/elements/g3dinference.md)
- [Elements overview](../../../../docs/user-guide/elements/elements.md)
