<!--hide_directive
```{eval-rst}
.. meta::
   :description: Describes the gvagenai element, which runs Vision Language Model inference on video using OpenVINO™ GenAI or an OpenAI-compatible server, and attaches the generated text as metadata.
   :keywords: DL Streamer, gvagenai, Vision Language Model, VLM, OpenVINO™ GenAI, video summarization, openai-http, generation-config, scheduler-config, pipeline-config
```
hide_directive-->

# gvagenai

Performs inference with Vision Language Models (VLMs) using OpenVINO™ GenAI.
Accepts video and text prompts as input, and outputs text description.
It can be used to generate text summarizations from video.

[Vision Language Models supported by OpenVINO™ GenAI](https://openvinotoolkit.github.io/openvino.genai/docs/supported-models/#vision-language-models-vlms)

[Prerequisite steps](../dev_guide/advanced_install/advanced_install_guide_compilation.md#step-5-install-openvino-genai)

## Overview

The `gvagenai` element runs a Vision Language Model over a video stream using the
OpenVINO™ GenAI `VLMPipeline`. It samples frames, groups them into fixed-size chunks, runs
one text-generation pass per chunk against a text prompt, and attaches the generated text
(plus optional performance metrics) as metadata. Pixel data is not modified.

Key operations:

- **Frame sampling**: `frame-rate` selects how many frames per second are forwarded to the model (`0` = all frames).
- **Frame selection**: `trigger-obj-classes` can force frames with selected upstream detection metadata to the model. With `frame-rate=0`, only matching frames are analyzed; with `frame-rate>0`, matching frames are analyzed in addition to regular sampling.
- **Chunking**: `chunk-size` frames are accumulated, then submitted together as one inference. Frames are presented either as independent images or as a single video clip (see [Vision Mode](#vision-mode)).
- **Text generation**: the prompt (`prompt` or `prompt-path`) and the accumulated frames are passed to the VLM. Decoding is controlled by [`generation-config`](#generation-config); batching/KV-cache behavior by [`scheduler-config`](#scheduler-config); device tuning by [`pipeline-config`](#pipeline-config).
- **Metadata attachment**: the result is attached as JSON and classification metadata (see [Metadata](#metadata)).

## Properties

| Property | Type | Description | Default |
| -------- | ---- | ----------- | ------- |
| backend | String | Inference backend: `openvino-genai` (local OpenVINO™ GenAI) or `openai-http` (remote OpenAI-compatible server). See [Backend](#backend). | openvino-genai |
| model-path | String | Path to the local OpenVINO™ GenAI VLM model directory (`openvino-genai` backend), or the model name to request from the server (`openai-http` backend). Required. | null |
| device | String | Inference device: `CPU`, `GPU`, `GPU.<id>`, or `NPU`. Used by the `openvino-genai` backend only. | CPU |
| prompt | String | Text prompt for the model. Exactly one of `prompt` or `prompt-path` must be set. May be updated at runtime. | null |
| prompt-path | String | Path to a text file containing the prompt. Alternative to `prompt`. | null |
| generation-config | String | Text-generation parameters as `KEY=VALUE,KEY=VALUE`. See [Generation Config](#generation-config). | null |
| scheduler-config | String | Continuous-batching scheduler parameters as `KEY=VALUE,KEY=VALUE`. Used by the `openvino-genai` backend only. See [Scheduler Config](#scheduler-config). | null |
| pipeline-config | String | OpenVINO™ device properties as `KEY=VALUE,KEY=VALUE`. Used by the `openvino-genai` backend only. See [Pipeline Config](#pipeline-config). | null |
| vision-mode | Enum | How accumulated frames are presented to the model: `image` or `video`. See [Vision Mode](#vision-mode). | image |
| frame-rate | Double | Frames sampled per second for inference. `0` processes all frames when `trigger-obj-classes` is unset; when it is set, `0` enables pure event-driven selection. See [Frame Selection](#frame-selection). | 0 |
| chunk-size | Unsigned Integer | Number of frames accumulated per inference call. | 1 |
| trigger-obj-classes | String | Comma-separated object class names from upstream `GstAnalyticsODMtd` detection metadata that force matching frames to be sent to the VLM. Empty/unset disables detection-based selection. See [Frame Selection](#frame-selection). | null |
| trigger-mode | Enum | How `trigger-obj-classes` are combined: `any` triggers when at least one listed class is detected; `all` requires every listed class in the same frame. | any |
| model-cache-path | String | Directory for caching compiled models (GPU/NPU only). Used by the `openvino-genai` backend only. | ov_cache |
| model-instance-id | String | Identifier for sharing a loaded model instance with other `gvagenai` elements, instead of loading a separate copy. Used by the `openvino-genai` backend only. See [Model Sharing](#model-sharing). | null |
| metrics | Boolean | Include performance metrics in the JSON output. | false |
| post-metrics | Boolean | Post a `dlstreamer/genai-request` bus message with the performance of every generation request. See [Per-request metrics](#per-request-metrics). `openvino-genai` backend only. | false |
| http-server-url | String | Base URL of the OpenAI-compatible server (e.g., `http://localhost:8000/v1`). Required for the `openai-http` backend. | null |
| http-api-key | String | Optional Bearer token / API key for the HTTP server. `openai-http` backend only. | null |
| http-timeout | String | Optional request timeout in milliseconds. `openai-http` backend only. | null |

## Configuration

### Backend

The `backend` property selects the inference backend:

| Value | Behavior |
| ----- | -------- |
| `openvino-genai` | (default) Runs the model locally via the OpenVINO™ GenAI `VLMPipeline`. Uses `model-path`, `device`, `model-cache-path`, `scheduler-config`, and `pipeline-config`. |
| `openai-http` | Sends frames and the prompt to a remote OpenAI-compatible Chat Completions server (vLLM, OVMS, Ollama, LM Studio, OpenAI, Azure OpenAI, ...). Uses `http-server-url`, `http-api-key`, and `http-timeout`; `model-path` is used as the model name in the request. |

With `openai-http`, frames are always sent as independent images (base64-encoded JPEG
data URLs) regardless of `vision-mode`, since the Chat Completions API has no video content
type. `scheduler-config`, `pipeline-config`, `device`, and `model-cache-path` are ignored by
this backend.

The diagram below shows the high-level architecture of how a chunk of frames flows
from `gvagenai` through the `openai-http` backend to the remote server:

![openai-http backend architecture diagram](../_images/http-backend-diagram.png)

### Model Sharing

By default (`model-instance-id` unset), each `gvagenai` element loads its own isolated
model instance. Set the same non-empty `model-instance-id` string on multiple `gvagenai`
elements (using the `openvino-genai` backend) in the same process — the same convention
used by `gvadetect`/`gvaclassify` — to make them share one loaded model instance instead of
each loading a redundant copy. This avoids duplicating model weights (which can be several GB)
when multiple streams (e.g., branches after a `tee`) use the same model.

Elements sharing a `model-instance-id` are expected to use matching `model-path`, `device`,
`model-cache-path`, `scheduler-config`, and `pipeline-config` — the value is used verbatim
as the cache key, so mismatched configuration under the same id is not detected and results
in whichever element built the instance first silently determining its behavior for all
sharers. `prompt` and `prompt-path` remain independent per element even when the underlying
model is shared. Inference calls on a shared instance are serialized across the elements
using it, so throughput per stream can drop under heavy multi-stream load — a trade-off for
lower memory usage.

This property is ignored by the `openai-http` backend, which is already stateless per
element; to share a model across separate **processes**, point multiple `openai-http`
elements at the same server (e.g., OVMS, vLLM) via `http-server-url` instead.

### Generation Config

The `generation-config` property accepts configuration parameters in
the `KEY=VALUE,KEY=VALUE` format. For detailed information about these
parameters, refer to the [OpenVINO™ GenAI API
reference](https://docs.openvino.ai/2026/api/genai_api/api.html)
and [Optimization Techniques](https://openvinotoolkit.github.io/openvino.genai/docs/category/optimization-techniques).

Available `generation-config` keys:

| Key                            | Type    | Comment                                          |
|--------------------------------|---------|--------------------------------------------------|
| max_new_tokens                 | Integer | Default: 100                                     |
| max_length                     | Integer |                                                  |
| ignore_eos                     | Boolean |                                                  |
| min_new_tokens                 | Integer |                                                  |
| eos_token_id                   | Integer |                                                  |
| stop_strings                   | String  | Semicolon-separated, e.g., `STOP;END;DONE`       |
| include_stop_str_in_output     | Boolean |                                                  |
| stop_token_ids                 | Integer | Semicolon-separated, e.g., `1;2;3`               |
| repetition_penalty             | Float   |                                                  |
| presence_penalty               | Float   |                                                  |
| frequency_penalty              | Float   |                                                  |
| num_beams                      | Integer |                                                  |
| num_beam_groups                | Integer |                                                  |
| diversity_penalty              | Float   |                                                  |
| length_penalty                 | Float   |                                                  |
| num_return_sequences           | Integer |                                                  |
| no_repeat_ngram_size           | Integer |                                                  |
| stop_criteria                  | Enum    | `StopCriteria`: `EARLY`, `HEURISTIC`, or `NEVER` |
| do_sample                      | Boolean |                                                  |
| temperature                    | Float   |                                                  |
| top_p                          | Float   |                                                  |
| top_k                          | Integer |                                                  |
| min_p                          | Float   |                                                  |
| rng_seed                       | Integer |                                                  |
| pruning_ratio                  | Integer | CDPruner; `0`-`100`, `0` disables                |
| relevance_weight               | Float   | CDPruner                                         |
| assistant_confidence_threshold | Float   |                                                  |
| num_assistant_tokens           | Integer |                                                  |
| max_ngram_size                 | Integer |                                                  |
| apply_chat_template            | Boolean |                                                  |

Boolean values are case-insensitive and accept `true`/`false`, `1`/`0`, `yes`/`no`,
or `on`/`off`. The same accepted forms apply to booleans in `scheduler-config`
and `pipeline-config`.

`pruning_ratio` and `relevance_weight` configure CDPruner visual-token pruning.
`pruning_ratio=0` (default) disables pruning.
For more information, see [Visual Token Pruning](https://openvinotoolkit.github.io/openvino.genai/docs/concepts/optimization-techniques/visual-token-pruning).

> [!NOTE]
> Structured output (`json_schema`, `regex`, `grammar`, `backend`) is currently not
> supported. Those values contain special characters (commas, spaces, and `=`)
> which cannot fit the `KEY=VALUE,KEY=VALUE` grammar.

Example:

```text
generation-config="max_new_tokens=100,temperature=0.7,do_sample=true"
```

### Scheduler Config

The `scheduler-config` property accepts configuration parameters in the
`KEY=VALUE,KEY=VALUE` format. For detailed information about these
parameters, refer to the [OpenVINO™ GenAI API
reference](https://docs.openvino.ai/2026/api/genai_api/api.html)
and [Optimization Techniques](https://openvinotoolkit.github.io/openvino.genai/docs/category/optimization-techniques).

Available `scheduler-config` keys:

| Key                                                 | Type    | Comment                                                             |
| --------------------------------------------------- | ------- | ------------------------------------------------------------------- |
| max_num_batched_tokens                              | Integer |                                                                     |
| num_kv_blocks                                       | Integer |                                                                     |
| cache_size                                          | Integer |                                                                     |
| num_linear_attention_blocks                         | Integer |                                                                     |
| cache_interval_multiplier                           | Integer |                                                                     |
| dynamic_split_fuse                                  | Boolean |                                                                     |
| use_cache_eviction                                  | Boolean | Enables the `cache_eviction_*` keys                                 |
| max_num_seqs                                        | Integer |                                                                     |
| enable_prefix_caching                               | Boolean |                                                                     |
| use_sparse_attention                                | Boolean | Enables the `sparse_attention_*` keys                               |
| cache_eviction_start_size                           | Integer |                                                                     |
| cache_eviction_recent_size                          | Integer |                                                                     |
| cache_eviction_max_cache_size                       | Integer |                                                                     |
| cache_eviction_aggregation_mode                     | Enum    | `AggregationMode`: `SUM`, `NORM_SUM`, or `ADAPTIVE_RKV`             |
| cache_eviction_apply_rotation                       | Boolean |                                                                     |
| cache_eviction_snapkv_window_size                   | Integer | `0` disables SnapKV aggregation                                     |
| cache_eviction_kvcrush_budget                       | Integer | KVCrush blocks; `0` disables                                        |
| cache_eviction_kvcrush_rng_seed                     | Integer |                                                                     |
| cache_eviction_kvcrush_anchor_point_mode            | Enum    | `AnchorPointMode`: `RANDOM`, `ZEROS`, `ONES`, `MEAN`, `ALTERNATING` |
| cache_eviction_adaptive_rkv_attention_mass          | Float   | Used with `ADAPTIVE_RKV` aggregation mode                           |
| cache_eviction_adaptive_rkv_window_size             | Integer | Used with `ADAPTIVE_RKV` aggregation mode                           |
| sparse_attention_mode                               | Enum    | `SparseAttentionMode`: `TRISHAPE` or `XATTENTION`                   |
| sparse_attention_num_last_dense_tokens_in_prefill   | Integer |                                                                     |
| sparse_attention_num_retained_start_tokens_in_cache | Integer | TRISHAPE mode                                                       |
| sparse_attention_num_retained_recent_tokens_in_cache | Integer | TRISHAPE mode                                                       |
| sparse_attention_xattention_threshold               | Float   | XATTENTION mode                                                     |
| sparse_attention_xattention_block_size              | Integer | XATTENTION mode                                                     |
| sparse_attention_xattention_stride                  | Integer | XATTENTION mode                                                     |

`cache_eviction_*` keys take effect only when `use_cache_eviction=true`, and
`sparse_attention_*` keys only when `use_sparse_attention=true`. The KVCrush
algorithm (`cache_eviction_kvcrush_*`) cannot be combined with the `ADAPTIVE_RKV`
aggregation mode.

Example:

```bash
scheduler-config="max_num_batched_tokens=256,cache_size=10,use_cache_eviction=true"
```

### Pipeline Config

The `pipeline-config` property accepts OpenVINO™ device properties in the
`KEY=VALUE,KEY=VALUE` format. These are passed to the pipeline at construction and
coerced to the expected type by the plugin. Refer to the [OpenVINO™ Query Device Properties - Configuration](https://docs.openvino.ai/2026/openvino-workflow/running-inference/inference-devices-and-modes/query-device-properties.html)
for an overview of setting and getting device properties.

Example:

```bash
pipeline-config="CACHE_MODE=OPTIMIZE_SPEED"
```

This sets `CACHE_MODE` (`OPTIMIZE_SPEED` or `OPTIMIZE_SIZE`), which controls model-cache
behavior.

#### Per-device properties

A key of the form `DEVICE.PROPERTY` nests `PROPERTY` under that device's property block
(`{"DEVICE_PROPERTIES": {"DEVICE": {...}}}`), while un-dotted keys remain top-level.

This is required for NPU KV-cache sizing on many VLMs, where the language-model
sub-graph is compiled for NPU and needs `MAX_PROMPT_LEN` / `MIN_RESPONSE_LEN` set on the
`NPU` device block specifically. See the [Inference with OpenVINO™ GenAI on NPU guide](https://docs.openvino.ai/2026/openvino-workflow-generative/inference-with-genai/inference-with-genai-on-npu.html)
for NPU-specific keys such as `GENERATE_HINT` and `PREFILL_HINT`.

Example:

```bash
pipeline-config="NPU.MAX_PROMPT_LEN=2048,NPU.MIN_RESPONSE_LEN=512"
```

This sets `MAX_PROMPT_LEN` and `MIN_RESPONSE_LEN` on the `NPU` device block.

### Vision Mode

The `vision-mode` property controls how the frames accumulated for one inference
(`chunk-size` frames) are presented to the model:

| Value   | Behavior                                                                |
| ------- | ----------------------------------------------------------------------- |
| `image` | (default) Frames are sent as independent images. Works with any VLM.    |
| `video` | Frames are sent as a single video clip. Requires a video-capable model. |

In `video` mode the frames are stacked into one clip and tagged with the model's native
video tag, so the model receives temporal context (frame ordering and, when available,
playback rate) rather than a set of unrelated stills. This is the correct mode for tasks
like action recognition or "describe what happens over time".

Video mode requires a model that supports video input, for example **Qwen2-VL**,
**Qwen2.5-VL**, **Qwen3-VL**, or **LLaVA-NeXT-Video**. Image-only models (e.g.,
Phi-3.5-vision, MiniCPM-V) must use `image` mode. For more information, see [Use Image or Video Tags in Prompt](https://openvinotoolkit.github.io/openvino.genai/docs/use-cases/image-processing/#use-image-or-video-tags-in-prompt).

The clip's frame rate is derived automatically from the input stream and the `frame-rate`
sampling property. For a single frame (`chunk-size=1`), `image` mode is preferred.

Example:

```bash
vision-mode=video chunk-size=16 frame-rate=2
```

### Frame Selection

`gvagenai` supports two complementary frame selection mechanisms:

| Mechanism | Properties | Behavior |
| --------- | ---------- | -------- |
| Fixed-rate sampling | `frame-rate` | Sends frames to the VLM at approximately the requested frames per second. `frame-rate=0` means all frames when no trigger is configured. |
| Detection-driven selection | `trigger-obj-classes`, `trigger-mode` | Sends frames whose upstream object-detection metadata matches selected classes. |

Detection-driven selection expects upstream detection metadata in `GstAnalyticsODMtd`
format, for example from `gvadetect`. Classification metadata is not used for triggering.
Class names in `trigger-obj-classes` must match the labels produced by the detector.

When `trigger-obj-classes` is set, `frame-rate` controls the selection mode:

| `frame-rate` value | Behavior |
| ------------------ | -------- |
| `0` | Pure event-driven mode: only frames matching `trigger-obj-classes` are sent to the VLM. |
| `>0` | Hybrid mode: regular `frame-rate` sampling is used, and matching trigger frames are sent in addition to the sampled frames. |

`trigger-mode=any` sends a frame when at least one configured class is detected.
`trigger-mode=all` sends a frame only when all configured classes are detected in the
same frame.
Selected frames follow the regular chunking behavior: `chunk-size=1` submits every
matching frame immediately, while larger values wait until that many selected frames have
been accumulated. Consecutive frames containing a matching object can therefore produce
multiple inference requests; the element does not perform event deduplication or apply a
trigger cooldown.

Pure event-driven example, where the VLM runs only on frames where `gvadetect` finds a
person:

```bash
gst-launch-1.0 filesrc location=video.mp4 ! decodebin3 ! \
  gvadetect model=${MODELS_PATH}/public/yolov8s/FP16/yolov8s.xml threshold=0.5 ! \
  gvagenai model-path=${GENAI_MODEL_PATH} device=CPU \
    prompt="Describe the detected object and whether the scene looks dangerous." \
    trigger-obj-classes=person trigger-mode=any \
    frame-rate=0 chunk-size=1 ! \
  gvametapublish file-path=genai_event_driven_output.json ! \
  fakesink async=false
```

Hybrid example, where the VLM runs at `2` fps and also runs whenever a car is detected:

```bash
gst-launch-1.0 filesrc location=video.mp4 ! decodebin3 ! \
  gvadetect model=${MODELS_PATH}/public/yolov8s/FP16/yolov8s.xml threshold=0.5 ! \
  gvagenai model-path=${GENAI_MODEL_PATH} device=CPU \
    prompt="Describe the scene." \
    trigger-obj-classes=car trigger-mode=any \
    frame-rate=2 chunk-size=1 ! \
  gvametapublish file-path=genai_hybrid_output.json ! \
  fakesink async=false
```

## Input/Output

- **Input**: `video/x-raw` in `RGB`, `RGBA`, `RGBx`, `BGR`, `BGRA`, `BGRx`, `NV12`, or `I420`; also `video/x-raw(memory:DMABuf)` (`DMA_DRM`) and `video/x-raw(memory:VAMemory)` (`NV12`) on Linux, and `video/x-raw(memory:D3D11Memory)` / `video/x-raw(memory:D3D12Memory)` (`NV12`, `BGRA`) on Windows. The element converts the frame to RGB internally; an explicit `videoconvert` is not required.
- **Output**: identical to input. The element operates in-place; pixel data is passed through unchanged, and only metadata is added.

## Metadata

`gvagenai` attaches the generated text as metadata rather than modifying the frame:

- **`GstAnalyticsClsMtd`**: the classification metadata, added on every frame once a result exists (the latest result persists across frames until the next inference). It carries the result as label + confidence on the buffer's `GstAnalyticsRelationMeta`.
- **`GstGVAJSONMeta`**: added on inference frames only (when a chunk completes). Its `message` is a JSON string with the generated `result`, a `confidence` score (when available), the frame `timestamp`/`timestamp_seconds`, and optionally a `metrics` block (load time, token counts, and latency/throughput statistics in milliseconds). Consume it with `gvametapublish`. Avoid placing a `gvametaconvert` after `gvagenai`; it will produce a second JSON message from the classification metadata, which is distinct from (and lacks the metrics/timestamp of) the one `gvagenai` already wrote.

**Confidence semantics**: for beam search or sampling, `confidence` is the per-token geometric-mean probability in `[0, 1]`. For greedy decoding the pipeline does not compute per-token scores, so confidence is unavailable and omitted from the JSON and reported as `0` in the classification metadata.

## Per-Request Metrics

With `post-metrics=true`, every completed generation request posts a `GST_MESSAGE_ELEMENT`
from the `gvagenai` element, with the structure name `dlstreamer/genai-request`. It carries
that request's time to first token, time per output token, durations, and token counts, as
measured by OpenVINO™ GenAI. The fields are listed in
[Structured Metrics Messages](../dev_guide/metrics_messages.md).

The `metrics` property is independent: it adds a `metrics` block to the JSON metadata, whose
values are averages over every request since the element started. Either property can be
set without the other.

Only the `openvino-genai` backend measures per-request performance. With `openai-http`, no
message is posted and a warning is logged once.

## Pipeline Examples

A script with source selection, scaling, and all options is provided in [samples/gstreamer/gst_launch/gvagenai](https://github.com/open-edge-platform/dlstreamer/tree/main/samples/gstreamer/gst_launch/gvagenai).

### Video Summarization to JSON

```bash
gst-launch-1.0 filesrc location=video.mp4 ! decodebin3 ! \
  gvagenai model-path=${GENAI_MODEL_PATH} device=CPU \
    prompt="Describe what you see in this video." \
    generation-config="max_new_tokens=100" \
    frame-rate=1 chunk-size=10 ! \
  gvametapublish file-path=genai_output.json ! \
  fakesink async=false
```

### Overlay the Result on the Video

```bash
gst-launch-1.0 filesrc location=video.mp4 ! decodebin3 ! \
  gvagenai model-path=${GENAI_MODEL_PATH} prompt="Describe the scene." chunk-size=10 ! \
  gvawatermark ! autovideosink
```

## Processing Pipeline

1. On `start`, validates `model-path` and the prompt, then constructs the OpenVINO™ GenAI `VLMPipeline` with the parsed `generation-config`, `scheduler-config`, and `pipeline-config`.
2. For each frame, applies fixed-rate sampling and optional detection-driven frame selection from `trigger-obj-classes`.
3. Converts each selected frame to an RGB tensor and appends it to the current chunk.
4. When the chunk reaches `chunk-size`, runs one inference over the accumulated frames (as images or as a single video clip per `vision-mode`) with the prompt, and attaches `GstGVAJSONMeta` to that frame.
5. Attaches `GstAnalyticsClsMtd` carrying the latest result to every frame so downstream elements can render it persistently.

## Element Details (gst-inspect-1.0)

```bash
Pad Templates:
  SINK template: 'sink'
    Availability: Always
    Capabilities:
      video/x-raw
                 format: { (string)RGB, (string)RGBA, (string)RGBx, (string)BGR, (string)BGRA, (string)BGRx, (string)NV12, (string)I420 }
                  width: [ 1, 2147483647 ]
                 height: [ 1, 2147483647 ]
              framerate: [ 0/1, 2147483647/1 ]
      video/x-raw(memory:DMABuf)
                 format: { (string)DMA_DRM }
                  width: [ 1, 2147483647 ]
                 height: [ 1, 2147483647 ]
              framerate: [ 0/1, 2147483647/1 ]
      video/x-raw(memory:VAMemory)
                 format: { (string)NV12 }
                  width: [ 1, 2147483647 ]
                 height: [ 1, 2147483647 ]
              framerate: [ 0/1, 2147483647/1 ]
      video/x-raw(memory:D3D11Memory)
                 format: { (string)NV12, (string)BGRA }
                  width: [ 1, 2147483647 ]
                 height: [ 1, 2147483647 ]
              framerate: [ 0/1, 2147483647/1 ]
      video/x-raw(memory:D3D12Memory)
                 format: { (string)NV12, (string)BGRA }
                  width: [ 1, 2147483647 ]
                 height: [ 1, 2147483647 ]
              framerate: [ 0/1, 2147483647/1 ]

  SRC template: 'src'
    Availability: Always
    Capabilities:
      video/x-raw
                 format: { (string)RGB, (string)RGBA, (string)RGBx, (string)BGR, (string)BGRA, (string)BGRx, (string)NV12, (string)I420 }
                  width: [ 1, 2147483647 ]
                 height: [ 1, 2147483647 ]
              framerate: [ 0/1, 2147483647/1 ]
      video/x-raw(memory:DMABuf)
                 format: { (string)DMA_DRM }
                  width: [ 1, 2147483647 ]
                 height: [ 1, 2147483647 ]
              framerate: [ 0/1, 2147483647/1 ]
      video/x-raw(memory:VAMemory)
                 format: { (string)NV12 }
                  width: [ 1, 2147483647 ]
                 height: [ 1, 2147483647 ]
              framerate: [ 0/1, 2147483647/1 ]
      video/x-raw(memory:D3D11Memory)
                 format: { (string)NV12, (string)BGRA }
                  width: [ 1, 2147483647 ]
                 height: [ 1, 2147483647 ]
              framerate: [ 0/1, 2147483647/1 ]
      video/x-raw(memory:D3D12Memory)
                 format: { (string)NV12, (string)BGRA }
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
  backend             : Inference backend: 'openvino-genai' (local) or 'openai-http' (remote OpenAI-compatible server)
                        flags: readable, writable
                        String. Default: "openvino-genai"
  chunk-size          : Number of frames in one inference
                        flags: readable, writable
                        Unsigned Integer. Range: 1 - 4294967295 Default: 1
  device              : Device to use (CPU, GPU, NPU, etc.)
                        flags: readable, writable
                        String. Default: "CPU"
  frame-rate          : Target frame-sampling rate in frames/s (approximate; 0 = process all frames)
                        (approximate; sampling uses a whole-number
                        input-frame interval, so the actual rate
                        is usually slightly lower).
                        Example with a 30 fps input:
                        10 - sample every 3rd input frame (10 sampled frames/s);
                        2 - sample every 15th input frame (2 sampled frames/s);
                        1 - sample every 30th input frame (1 sampled frame/s);
                        0.5 - sample every 60th input frame (1 sampled frame every 2 s);
                        0.1 - sample every 300th input frame (1 sampled frame every 10 s);
                        0 - process every input frame (30 sampled frames/s).
                        Higher values result in more frequent inference
                        and higher computational cost;
                        Lower values mean less frequent, cheaper sampling.
                        flags: readable, writable
                        Double. Range:               0 -   1.797693e+308 Default:               0
  generation-config   : Generation configuration as KEY=VALUE,KEY=VALUE format
                        flags: readable, writable
                        String. Default: null
  http-api-key        : Optional Bearer token / API key for the HTTP server
                        flags: readable, writable
                        String. Default: null
  http-server-url     : Base URL of the OpenAI-compatible server (e.g. http://localhost:8000/v1)
                        flags: readable, writable
                        String. Default: null
  http-timeout        : Optional request timeout in milliseconds
                        flags: readable, writable
                        String. Default: null
  metrics             : Include performance metrics in JSON output
                        flags: readable, writable
                        Boolean. Default: false
  model-cache-path    : Path for caching compiled models (GPU/NPU only)
                        flags: readable, writable
                        String. Default: "ov_cache"
  model-instance-id   : Identifier for sharing a loaded model instance between gvagenai elements of the same type. Elements with the same model-instance-id will share the model and inference engine (avoiding redundant model loads); leave unset (default) for an isolated, unshared instance. Ignored by the 'openai-http' backend.
                        flags: readable, writable
                        String. Default: null
  model-path          : Path to the local GenAI model ('openvino-genai' backend), or the model name to request from the server ('openai-http' backend)
                        flags: readable, writable
                        String. Default: null
  name                : The name of the object
                        flags: readable, writable
                        String. Default: "gvagenai0"
  parent              : The parent of the object
                        flags: readable, writable
                        Object of type "GstObject"
  pipeline-config     : OpenVINO device properties passed to the pipeline at construction, as KEY=VALUE,KEY=VALUE format
                        flags: readable, writable
                        String. Default: null
  post-metrics        : Post a "dlstreamer/genai-request" element message on the bus with the performance of every generation request. Supported by the 'openvino-genai' backend only.
                        flags: readable, writable
                        Boolean. Default: false
  prompt              : Text prompt for the GenAI model
                        flags: readable, writable
                        String. Default: null
  prompt-path         : Path to text prompt file for the GenAI model
                        flags: readable, writable
                        String. Default: null
  qos                 : Handle Quality-of-Service events
                        flags: readable, writable
                        Boolean. Default: false
  scheduler-config    : Scheduler configuration as KEY=VALUE,KEY=VALUE format
                        flags: readable, writable
                        String. Default: null
  trigger-mode        : How trigger-obj-classes are combined: 'any' sends the frame if at least one class is detected, 'all' requires every listed class to be detected in the same frame.
                        flags: readable, writable
                        Enum "GstGvaGenAITriggerMode" Default: 0, "any"
                           (0): any              - Trigger when any of trigger-obj-classes is detected
                           (1): all              - Trigger only when all trigger-obj-classes are detected
  trigger-obj-classes : Comma-separated object class names from upstream detection metadata (GstAnalyticsODMtd, e.g. gvadetect) that force a frame to be sent to the VLM, e.g. "person,fire". With frame-rate>0 these frames are sent in addition to the time-sampled ones; with frame-rate=0 only matching frames are sent (event-driven). Empty/unset disables the trigger.
                        flags: readable, writable
                        String. Default: null
  vision-mode         : How accumulated frames are presented to the model: as independent images, or as one video clip. Video mode requires a video-capable model
                        flags: readable, writable
                        Enum "GstGvaGenAIVisionMode" Default: 0, "image"
                           (0): image            - Present accumulated frames as independent images
                           (1): video            - Present accumulated frames as one video clip
```
