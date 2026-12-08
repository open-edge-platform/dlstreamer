# Multi-Stream Multi-GPU Object Detection

This sample runs object detection on many RTSP camera streams, spread over one or more Intel GPUs. Each GPU decodes
and runs inference on its own streams.

## Purpose and Use Cases

A system with several GPUs (discrete cards, or integrated plus discrete) can analyze far more cameras than any single
GPU can. How the pipelines are laid out across processes and GPUs matters as much as the pipeline itself. This sample
shows a layout that scales:

```mermaid
graph LR
    M["main process"] --> W0["worker GPU.0"]
    M --> W1["worker GPU.1"]
    W0 --> P0["pipeline per stream:<br/>rtspsrc → VA decode → gvadetect → fakesink"]
    W1 --> P1["pipeline per stream:<br/>rtspsrc → VA decode → gvadetect → fakesink"]
```

* __One worker process per GPU.__ Several processes that share one GPU make the GPU switch contexts between them, which
  costs throughput. One process per GPU avoids this, and the GPUs stay independent of each other.
* __One pipeline per stream.__ All branches of a single pipeline (for example, one `gst-launch-1.0` command with N
  branches) share one VA display, and every VA call is serialized on it. Separate pipelines get separate VA displays.
  Separate pipelines also isolate failures: a camera that disconnects or sends bad data affects only its own pipeline,
  which is rebuilt while the other streams keep running.
* __Shared inference instances.__ Every `--streams-per-instance` streams of a GPU share one `gvadetect` model instance
  (`model-instance-id`), so frames from different cameras are batched together and the model is loaded once per group
  instead of once per stream.
* __Everything on the GPU.__ Decoding, scaling and inference stay on the same GPU (VA memory and
  `pre-process-backend=va-surface-sharing`), so frames are never copied to system memory.

Typical use cases are network video recorders, video analytics servers and capacity planning: finding how many camera
streams a given system handles in real time. The pipeline is kept minimal (pull, decode, detect) so that the numbers
reflect the system rather than the application. Add metadata publishing, tracking or classification after
`gvadetect` as your application requires.

## Prerequisites

### Install DL Streamer

Use the DL Streamer Docker image with access to all GPUs:

```sh
docker pull intel/dlstreamer:latest
docker run --init -it --rm \
    --device /dev/dri \
    --group-add $(stat -c "%g" /dev/dri/render* | head -n 1) \
    intel/dlstreamer:latest
cd /opt/intel/dlstreamer/samples/gstreamer/python/multi_stream_multi_gpu
```

Or install DL Streamer on the host (see the
[DL Streamer Installation Guide](../../../../docs/user-guide/install/install_guide_index.md)). The sample needs only
the Python packages that come with DL Streamer (GStreamer Python bindings and OpenVINO™).

### Prepare an RTSP Test Stream

The sample needs one H.265 RTSP stream: every stream of the test opens the same URL, so a single source is enough to
load all GPUs with any number of streams. Use your own camera, or generate a test stream with
`prepare_rtsp_source.sh`:

```sh
./prepare_rtsp_source.sh start
```

On first use, the script:

1. downloads a 1080p 25 fps traffic video from Pexels
   ([video 2431853](https://www.pexels.com/video/2431853/), free to use under the
   [Pexels license](https://www.pexels.com/license/));
2. converts the video to H.265 (no B-frames, an IDR frame every 2 seconds, no audio);
3. downloads the [mediamtx](https://github.com/bluenviron/mediamtx) RTSP server and starts it on port 8554. If an RTSP
   server already listens on that port, the script publishes to it instead.

Then the script loops the video into `rtsp://127.0.0.1:8554/stream`. All files go to `./rtsp_source` (set `WORK_DIR`
to change it, and `RTSP_PORT` to use another port).

```sh
./prepare_rtsp_source.sh status    # server and publisher state
./prepare_rtsp_source.sh stop      # stop the publisher, and the server if the script started it
```

The script needs `curl`, `tar` and `ffmpeg` with `libx265`, all included in the DL Streamer image. Behind a proxy,
pass the proxy variables to the container (for example `docker run -e https_proxy ...`) so that the downloads work.

### List the GPUs

```sh
python3 list_gpus.py
```

The script prints every GPU that OpenVINO™ sees, with its PCI address, render node and VA H.265 decoder element:

```
DEVICE  TYPE      PCI           RENDER NODE         VA H.265 DECODER     NAME
GPU.0   discrete  0000:03:00.0  /dev/dri/renderD128  vah265dec            ...
GPU.1   discrete  0000:85:00.0  /dev/dri/renderD129  varenderD129h265dec  ...
```

Pass the values of the `DEVICE` column to `--gpus`. The sample uses the decoder of the same PCI device as the
inference device, so decoding and inference of a stream never run on different GPUs. A GPU without a VA H.265 decoder
cannot be used (its VA driver or the GStreamer `va` plugin is missing).

Integrated GPUs are listed too. They share memory bandwidth and power with the CPU, so give them fewer streams than a
discrete GPU, or leave them out.

### Prepare a Model

Supply a detection model in OpenVINO™ IR format and pass its `.xml` with `--model`. For example, YOLO11n can be
exported with [scripts/download_models](../../../../scripts/download_models/README.md).

## Run the Sample

```sh
python3 multi_stream_multi_gpu.py \
    --url rtsp://127.0.0.1:8554/stream \
    --model /path/to/yolo11n/FP16/yolo11n.xml \
    --gpus GPU.0 GPU.1 \
    --streams-per-gpu 16
```

This runs 16 streams on each GPU, 32 in total, each of them a separate RTSP session to the same URL. Change the number
of streams with `--streams-per-gpu` only. Press Ctrl+C to stop: the main process stops every worker once, and each worker drains its pipelines before
exiting.

| Option | Description |
|---|---|
| `--url` | H.265 RTSP URL, opened once per stream, required |
| `--model` | OpenVINO™ IR (`.xml`) of a detection model, required |
| `--gpus` | OpenVINO™ GPU devices to use, from `list_gpus.py`, required |
| `--streams-per-gpu` | number of streams on each GPU, required |
| `--streams-per-instance` | streams of a GPU that share one inference instance (default: 16) |
| `--batch-size` | `gvadetect` batch-size (default: 8) |
| `--nireq` | `gvadetect` nireq, 0 lets OpenVINO™ choose (default: 0) |
| `--threshold` | `gvadetect` detection threshold (default: 0.3) |
| `--stats-interval` | seconds between statistics lines (default: 10) |

### Output

Each worker prints one statistics line per interval for its GPU. With the test stream and YOLO11n on two Intel® Arc™
Pro B60 GPUs:

```
08:35:31 [GPU.0] 16/16 playing | fps 400.0, per stream avg 25.0 min 24.9 | dropped 0.00% | reconnects 0
08:35:31 [GPU.1] 16/16 playing | fps 400.0, per stream avg 25.0 min 24.9 | dropped 0.00% | reconnects 0
```

* __playing__: streams that delivered frames, out of the streams of this GPU
* __fps__: frames per second through all streams of the GPU; __per stream__: average and slowest stream
* __dropped__: frames dropped by the leaky queue in front of `gvadetect` because inference did not keep up
* __reconnects__: pipelines rebuilt after an error, the end of the stream, or 5 seconds without a frame

The first interval shows lower values while the pipelines start. When a stream ends or fails, a line names the
stream and the reason, and the stream is rebuilt every 3 seconds until its source is back.

A GPU is at capacity when the slowest stream falls below the camera frame rate, or frames start being dropped. To find
the capacity of a system, raise `--streams-per-gpu` step by step and watch these values.

## See also

* [Samples overview](../../../README.md)
