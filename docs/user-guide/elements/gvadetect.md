<!--hide_directive
```{eval-rst}
.. meta::
   :description: Describes the gvadetect element, which performs object detection using SSD-like, YOLO, YOLOX, and FasterRCNN-like models, and how to change its properties at runtime.
   :keywords: DL Streamer, gvadetect, object detection, SSD, YOLO, YOLOX, FasterRCNN, Windows, D3D11, D3D12, set-runtime-property, threshold, inference-interval
```
hide_directive-->

# gvadetect

Performs object detection using SSD-like (including MobileNet-V1/V2 and
ResNet), YOLOv5 - YOLO26, YOLOX, RT-DETR, RF-DETR, Mask R-CNN and
FasterRCNN-like object detection models.

On Windows, the element also accepts `video/x-raw(memory:D3D11Memory)` and
`video/x-raw(memory:D3D12Memory)` in `NV12` and `BGRA`, and the properties differ
from the Linux listing below:

- `pre-process-backend` accepts `ie`, `opencv`, `d3d11`, `d3d11-surface-sharing`,
  `d3d12`, `d3d12-surface-sharing`, and `opencl` (D3D11Memory, D3D12Memory and system memory, see
  [OpenCL pre-processing backend](../dev_guide/model_preparation.md#opencl-pre-processing-backend)).
  If it is not set, both D3D memory types are accepted and the backend is selected from the negotiated memory:
  `d3d12-surface-sharing` or `d3d11-surface-sharing` on GPU, `d3d12-surface-sharing`
  (`d3d12` with `batch-size` above 1) or `d3d11` on Neural Processing Unit (NPU), and
  `ie` for system memory. A `d3d11` backend accepts only D3D11Memory, a `d3d12`
  backend only D3D12Memory, and `opencl` both. See
  [Windows pre-processing backends](../dev_guide/model_preparation.md#windows-pre-processing-backends).
- `share-d3d-ctx` (Boolean, default `true`) replaces `share-va-display-ctx`. It
  controls whether the upstream D3D11/D3D12 device is reused for inference
  (`true`) or a new device is created (`false`).
- `scale-method` is not available.

```text
Pad Templates:
  SINK template: 'sink'
    Availability: Always
    Capabilities:
      video/x-raw
                format: { (string)BGRx, (string)BGRA, (string)BGR, (string)NV12, (string)I420 }
                  width: [ 1, 2147483647 ]
                height: [ 1, 2147483647 ]
              framerate: [ 0/1, 2147483647/1 ]
      video/x-raw(memory:DMABuf)
                format: { (string)DMA_DRM }
                  width: [ 1, 2147483647 ]
                height: [ 1, 2147483647 ]
              framerate: [ 0/1, 2147483647/1 ]
      video/x-raw(memory:VASurface)
                format: { (string)NV12 }
                  width: [ 1, 2147483647 ]
                height: [ 1, 2147483647 ]
              framerate: [ 0/1, 2147483647/1 ]
      video/x-raw(memory:VAMemory)
                format: { (string)NV12 }
                  width: [ 1, 2147483647 ]
                height: [ 1, 2147483647 ]
              framerate: [ 0/1, 2147483647/1 ]

  SRC template: 'src'
    Availability: Always
    Capabilities:
      video/x-raw
                format: { (string)BGRx, (string)BGRA, (string)BGR, (string)NV12, (string)I420 }
                  width: [ 1, 2147483647 ]
                height: [ 1, 2147483647 ]
              framerate: [ 0/1, 2147483647/1 ]
      video/x-raw(memory:DMABuf)
                format: { (string)DMA_DRM }
                  width: [ 1, 2147483647 ]
                height: [ 1, 2147483647 ]
              framerate: [ 0/1, 2147483647/1 ]
      video/x-raw(memory:VASurface)
                format: { (string)NV12 }
                  width: [ 1, 2147483647 ]
                height: [ 1, 2147483647 ]
              framerate: [ 0/1, 2147483647/1 ]
      video/x-raw(memory:VAMemory)
                format: { (string)NV12 }
                  width: [ 1, 2147483647 ]
                height: [ 1, 2147483647 ]
              framerate: [ 0/1, 2147483647/1 ]

Element has no clocking capabilities.
Element has no URI handling capabilities.

Pads:
  SINK: 'sink'
    Pad Template: 'sink'
  SRC: 'src'
    Pad Template: 'src'

Element Properties:
  batch-size          : Number of frames batched together for a single inference. If the batch-size is 0, then it will be set by default to be optimal for the device. Not all models support batching. Use model optimizer to ensure that the model has batching support.
                        flags: readable, writable
                        Unsigned Integer. Range: 0 - 1024 Default: 0
  batch-timeout       : Timeout (ms) for OpenVINO™ Automatic Batching. Waits for batch to accumulate inference requests before execution. If the number of frames collected reaches batch-size, inference is executed with a full batch and the timer is reset. If timeout occurs before collecting all frames specified by batch-size, inference is executed on collected frames individually (as if batch-size=1) and the timer is reset. If batch-timeout is set to 0, it operates as if batch-size were set to 1, executing inference on individual frames. Value -1 disables timeout, waiting indefinitely for full batch. Note: Not supported with VA/OpenCL backends (pre-process-backend=va, va-surface-sharing or opencl).
                        flags: readable, writable
                        Integer. Range: -1 - 2147483647 Default: -1
  core-pinning        : List or range of CPU cores to pin this inference element to (e.g., '0-3' or '0,2,3').
                        flags: readable, writable
                        String. Default: null
  cpu-throughput-streams: Deprecated. Use ie-config=CPU_THROUGHPUT_STREAMS=<number-streams> instead
                        flags: readable, writable, deprecated
                        Unsigned Integer. Range: 0 - 4294967295 Default: 0
  custom-postproc-lib : Path to the .so file defining custom model output converter. The library must implement the Convert function: void Convert(GstTensorMeta *outputTensors, const GstStructure *network, const GstStructure *params, GstAnalyticsRelationMeta *relationMeta);
                        flags: readable, writable
                        String. Default: null
  custom-preproc-lib  : Path to the .so file defining custom input image pre-processing
                        flags: readable, writable
                        String. Default: null
  device              : Target device for inference. Please see OpenVINO™ Toolkit documentation for list of supported devices.
                        flags: readable, writable
                        String. Default: "CPU"
  gpu-throughput-streams: Deprecated. Use ie-config=GPU_THROUGHPUT_STREAMS=<number-streams> instead
                        flags: readable, writable, deprecated
                        Unsigned Integer. Range: 0 - 4294967295 Default: 0
  ie-config           : Comma separated list of KEY=VALUE parameters for Inference Engine configuration. See OpenVINO™ Toolkit documentation for available parameters
                        flags: readable, writable
                        String. Default: ""
  inference-interval  : Interval between inference requests. An interval of 1 (Default) performs inference on every frame. An interval of 2 performs inference on every other frame. An interval of N performs inference on every Nth frame.
                        flags: readable, writable
                        Unsigned Integer. Range: 1 - 4294967295 Default: 1
  inference-region    : Identifier responsible for the region on which inference will be performed
                        flags: readable, writable
                        Enum "InferenceRegionType3" Default: 0, "full-frame"
                          (0): full-frame       - Perform inference for full frame
                          (1): roi-list         - Perform inference for roi list
  labels              : Array of object classes. It could be set as the following example: labels=<label1,label2,label3>
                        flags: readable, writable
                        String. Default: null
  labels-file         : Path to .txt file containing object classes (one per line)
                        flags: readable, writable
                        String. Default: null
  model               : Path to inference model network file
                        flags: readable, writable
                        String. Default: null
  model-instance-id   : Identifier for sharing a loaded model instance between elements of the same type. Elements with the same model-instance-id will share all model and inference engine related properties
                        flags: readable, writable
                        String. Default: null
  model-proc          : Path to JSON file with description of input/output layers pre-processing/post-processing
                        flags: readable, writable
                        String. Default: null
  name                : The name of the object
                        flags: readable, writable
                        String. Default: "gvadetect0"
  nireq               : Number of inference requests
                        flags: readable, writable
                        Unsigned Integer. Range: 0 - 1024 Default: 0
  no-block            : (Experimental) Option to help maintain frames per second of incoming stream. Skips inference on an incoming frame if all inference requests are currently processing outstanding frames
                        flags: readable, writable, deprecated
                        Boolean. Default: false
  object-class        : Filter for Region of Interest class label on this element input
                        flags: readable, writable
                        String. Default: null
  ov-extension-lib    : Path to the .so file defining custom OpenVINO operations.
                        flags: readable, writable
                        String. Default: null
  parent              : The parent of the object
                        flags: readable, writable
                        Object of type "GstObject"
  pre-process-backend : Select a pre-processing method (color conversion, resize and crop), one of 'ie', 'opencv', 'va', 'va-surface-sharing', 'vaapi', 'vaapi-surface-sharing', 'opencl'. If not set, it will be selected automatically: 'va' for VAMemory and DMABuf, 'ie' for SYSTEM memory. 'opencl' pre-processes VAMemory, DMABuf or SYSTEM memory frames with an OpenCL kernel on the GPU, straight into the model input, for any device; it is used only when selected.
                        flags: readable, writable
                        String. Default: ""
  pre-process-config  : Comma separated list of KEY=VALUE parameters for image processing pipeline configuration
                        flags: readable, writable
                        String. Default: ""
  qos                 : Handle Quality-of-Service events
                        flags: readable, writable
                        Boolean. Default: false
  reshape             : If true, model input layer will be reshaped to resolution of input frames (no resize operation before inference). Note: this feature has limitations, not all network supports reshaping.
                        flags: readable, writable
                        Boolean. Default: false
  reshape-height      : Height to which the network will be reshaped.
                        flags: readable, writable
                        Unsigned Integer. Range: 0 - 4294967295 Default: 0
  reshape-width       : Width to which the network will be reshaped.
                        flags: readable, writable
                        Unsigned Integer. Range: 0 - 4294967295 Default: 0
  scale-method        : Scale method to use in pre-preprocessing before inference. Only default and scale-method=fast (VAAPI based) supported in this element
                        flags: readable, writable
                        String. Default: null
  scheduling-policy   : Scheduling policy across streams sharing same model instance: throughput (select first incoming frame), latency (select frames with earliest presentation time out of the streams sharing same model-instance-id; recommended batch-size less than or equal to the number of streams)
                        flags: readable, writable
                        String. Default: "throughput"
  share-va-display-ctx: Whether to share VA Display context across inference elements: true (share context, default), false (do not share context)
                        flags: readable, writable
                        Boolean. Default: true
  threshold           : Threshold for detection results. Only regions of interest with confidence values above the threshold will be added to the frame
                        flags: readable, writable
                        Float. Range: 0 - 1 Default: 0.5
```

## Changing Properties at Runtime

`threshold` and `inference-interval` can be changed while the pipeline is running, with `g_object_set()` or
`Gst.Element.set_property()` from any thread, and take effect without a restart. They are the only properties that
`gst-inspect-1.0` marks as "changeable in NULL, READY, PAUSED or PLAYING state". Any other property is refused once the
element has started: the value is not changed and a warning is logged.

To know whether a change was accepted, use the `set-runtime-property` action signal. It takes the name of the property
and its value as text, and returns a `Gst.Structure` with the fields `status`, `code`, `message`, `property`,
`previous`, and `current`:

| `status` | `code` | Meaning |
| --- | --- | --- |
| 0 | `APPLIED` | The property was set and reads back with the new value |
| 1 | `NOT_FOUND` | There is no such property |
| 2 | `NOT_MUTABLE` | The property cannot be changed in the current state of the element |
| 3 | `INVALID_VALUE` | The value is not of the type of the property, or is out of its range |
| 4 | `NOT_APPLIED` | The property did not take the value |

```python
result = detect.emit("set-runtime-property", "threshold", "0.8")
if result.get_value("status") != 0:
    print(result.get_value("code"), result.get_value("message"))
```

A request that is refused changes nothing, and the pipeline keeps running.

- `inference-interval` applies from the next frame. When elements share a model (same `model-instance-id`), an
  element that has no `inference-interval` of its own takes the one of the element that defines the model. An interval
  that was set explicitly, before the start or while running, is kept.
- `threshold` applies from the next inference result that is converted. A result that is being converted at the very
  moment of the change may be filtered partly with the old and partly with the new value. Setting `threshold` while
  running overrides the confidence threshold of the model for all of its output layers, in the same way as setting it
  before the start does. When elements share a model, each one filters its own frames with its own threshold.
