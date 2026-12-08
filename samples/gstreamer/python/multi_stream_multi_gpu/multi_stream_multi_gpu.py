# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================

"""
Object detection on many H.265 RTSP streams over several Intel GPUs (list them with list_gpus.py).
Every stream opens the same URL, so one RTSP source is enough to load all GPUs.

- one worker process per GPU
- one pipeline per stream: rtspsrc -> VA decode -> gvadetect -> fakesink, all on the GPU of its worker
- every --streams-per-instance streams of a GPU share one inference instance (their frames are batched together)
- a stream that fails or stalls is rebuilt; the other streams keep running
"""

import argparse
import glob
import multiprocessing
import os
import re
import signal
import sys
import time

import gi

gi.require_version("Gst", "1.0")
from gi.repository import GLib, Gst  # pylint: disable=wrong-import-position

try:
    gi.require_version("GLibUnix", "2.0")
    from gi.repository import GLibUnix  # pylint: disable=wrong-import-position

    unix_signal_add = GLibUnix.signal_add
except (ValueError, ImportError):
    unix_signal_add = GLib.unix_signal_add

RECONNECT_S = 3
STALL_S = 5


def log(tag, text):
    """print one line with time and tag"""
    print(f"{time.strftime('%H:%M:%S')} [{tag}] {text}", flush=True)


def find_gpus():
    """every OpenVINO GPU with its PCI address, render node and VA element prefix ("" when not found)"""
    import openvino as ov  # pylint: disable=import-outside-toplevel

    Gst.init(None)
    prefix = {}
    for factory in Gst.Registry.get().get_feature_list(Gst.ElementFactory):
        m = re.fullmatch(r"(va(?:renderD\d+)?)h265dec", factory.get_name())
        if m:
            prefix[factory.create(None).get_property("device-path")] = m[1]
    # sysfs, not /dev/dri/by-path: containers get the device nodes but not the udev links
    nodes = {}
    for render in glob.glob("/sys/class/drm/renderD*"):
        nodes[os.path.basename(os.path.realpath(os.path.join(render, "device")))] = "/dev/dri/" + os.path.basename(render)
    core = ov.Core()
    gpus = []
    for dev in core.available_devices:
        if not dev.startswith("GPU"):
            continue
        pci = core.get_property(dev, "DEVICE_PCI_INFO")
        addr = f"{pci.domain:04x}:{pci.bus:02x}:{pci.device:02x}.{pci.function:x}"
        node = nodes.get(addr, "")
        gpus.append({
            "device": dev,
            "type": str(core.get_property(dev, "DEVICE_TYPE")).rsplit(".", 1)[-1].lower(),
            "name": core.get_property(dev, "FULL_DEVICE_NAME"),
            "pci": addr,
            "node": node,
            "va": prefix.get(node, ""),
        })
    return gpus


class Stream:  # pylint: disable=too-many-instance-attributes
    """one RTSP stream: its pipeline, frame counters and reconnect state"""

    def __init__(self, sid, url, gpu, instance, args):
        self.sid, self.url, self.gpu, self.instance, self.args = sid, url, gpu, instance, args
        self.pipeline = None
        self.retry_id = 0
        self.state = "connecting"
        self.frames_in = self.frames_out = 0
        self.reported_in = self.reported_out = 0
        self.reconnects = 0
        self.last_frame = time.monotonic()

    def describe(self):
        """gst-launch style description of the pipeline of this stream"""
        dev, va = self.gpu["device"], self.gpu["va"]
        a = self.args
        return (
            f'rtspsrc location="{self.url}" protocols=tcp ! rtph265depay ! h265parse '
            f"! {va}h265dec ! {va}postproc ! video/x-raw(memory:VAMemory),format=NV12 "
            "! queue name=in max-size-buffers=4 max-size-bytes=0 max-size-time=0 leaky=downstream "
            f'! gvadetect model="{a.model}" device={dev} pre-process-backend=va-surface-sharing '
            f"model-instance-id=inf{self.instance} batch-size={a.batch_size} nireq={a.nireq} "
            f"threshold={a.threshold} "
            "! queue ! fakesink name=out sync=false async=false"
        )

    def start(self):
        """build the pipeline and set it to PLAYING"""
        self.retry_id = 0
        self.pipeline = Gst.parse_launch(self.describe())
        bus = self.pipeline.get_bus()
        bus.add_signal_watch()
        bus.connect("message", self.on_message)
        self.pipeline.get_by_name("in").get_static_pad("sink").add_probe(Gst.PadProbeType.BUFFER, self.on_in)
        self.pipeline.get_by_name("out").get_static_pad("sink").add_probe(Gst.PadProbeType.BUFFER, self.on_out)
        self.last_frame = time.monotonic()
        self.state = "connecting"
        if self.pipeline.set_state(Gst.State.PLAYING) == Gst.StateChangeReturn.FAILURE:
            self.restart("cannot start")
        return GLib.SOURCE_REMOVE

    def stop(self):
        """tear the pipeline down"""
        if self.pipeline is not None:
            self.pipeline.get_bus().remove_signal_watch()
            self.pipeline.set_state(Gst.State.NULL)
            self.pipeline = None

    def restart(self, why):
        """tear the pipeline down and build it again after RECONNECT_S"""
        if self.retry_id:
            return GLib.SOURCE_REMOVE
        self.stop()
        self.reconnects += 1
        self.state = "reconnecting"
        log(self.gpu["device"], f"stream {self.sid} {why}, reconnecting in {RECONNECT_S}s")
        self.retry_id = GLib.timeout_add_seconds(RECONNECT_S, self.start)
        return GLib.SOURCE_REMOVE

    def on_in(self, _pad, _info):
        """count a frame entering the inference branch"""
        self.frames_in += 1
        return Gst.PadProbeReturn.OK

    def on_out(self, _pad, _info):
        """count a frame leaving the pipeline"""
        self.state = "playing"
        self.frames_out += 1
        self.last_frame = time.monotonic()
        return Gst.PadProbeReturn.OK

    def on_message(self, _bus, msg):
        """rebuild the stream on an error or the end of the stream"""
        # a pipeline must not be set to NULL from its own bus callback
        if msg.type == Gst.MessageType.ERROR:
            err, _ = msg.parse_error()
            GLib.idle_add(self.restart, f"error from {msg.src.get_name()}: {err.message}")
        elif msg.type == Gst.MessageType.EOS:
            GLib.idle_add(self.restart, "ended")

    def check_stall(self):
        """rebuild the stream when no frame came out for STALL_S"""
        if self.pipeline is not None and time.monotonic() - self.last_frame > STALL_S:
            self.restart(f"no frame for {STALL_S}s")


def report(gpu, streams, interval):
    """print the statistics of one GPU for the last interval"""
    fps, total_in, total_out = [], 0, 0
    for s in streams:
        d_in, d_out = s.frames_in - s.reported_in, s.frames_out - s.reported_out
        s.reported_in, s.reported_out = s.frames_in, s.frames_out
        total_in, total_out = total_in + d_in, total_out + d_out
        if s.state == "playing":
            fps.append(d_out / interval)
    per = f"avg {sum(fps) / len(fps):.1f} min {min(fps):.1f}" if fps else "-"
    dropped = f"{max(0.0, 1 - total_out / total_in):.2%}" if total_in else "-"
    log(
        gpu["device"],
        f"{len(fps)}/{len(streams)} playing | fps {total_out / interval:.1f}, per stream {per} | "
        f"dropped {dropped} | reconnects {sum(s.reconnects for s in streams)}",
    )
    return GLib.SOURCE_CONTINUE


def shutdown(streams, timeout_s=10):
    """stop every stream of a GPU"""
    # EOS first, so the inference requests in flight complete before the pipelines are torn down
    live = []
    for s in streams:
        if s.retry_id:
            GLib.source_remove(s.retry_id)
        if s.pipeline is not None:
            s.pipeline.get_bus().remove_signal_watch()
            s.pipeline.send_event(Gst.Event.new_eos())
            live.append(s)
    deadline = time.monotonic() + timeout_s
    for s in live:
        left = max(0.0, deadline - time.monotonic())
        s.pipeline.get_bus().timed_pop_filtered(int(left * Gst.SECOND), Gst.MessageType.EOS | Gst.MessageType.ERROR)
    for s in live:
        s.pipeline.set_state(Gst.State.NULL)


def run_gpu(gpu, first_sid, args):
    """worker process: every stream of one GPU"""
    # own session: Ctrl+C reaches the main process only, which stops every worker once
    os.setsid()
    Gst.init(None)
    streams = [
        Stream(first_sid + i, args.url, gpu, i // args.streams_per_instance, args)
        for i in range(args.streams_per_gpu)
    ]
    loop = GLib.MainLoop()
    for sig in (signal.SIGINT, signal.SIGTERM):
        unix_signal_add(GLib.PRIORITY_DEFAULT, sig, loop.quit)

    def check_stalls():
        """rebuild stalled streams"""
        for s in streams:
            s.check_stall()
        return GLib.SOURCE_CONTINUE

    GLib.timeout_add_seconds(1, check_stalls)
    GLib.timeout_add_seconds(args.stats_interval, report, gpu, streams, args.stats_interval)
    log(gpu["device"], f"{gpu['name']} {gpu['pci']} {gpu['node']}: {len(streams)} streams")
    for s in streams:
        s.start()
    loop.run()
    shutdown(streams)
    log(gpu["device"], "stopped")


def main():
    """parse the arguments, find the GPUs, run one worker per GPU"""
    p = argparse.ArgumentParser(description="Many H.265 RTSP streams, object detection on Intel GPUs")
    p.add_argument("--url", required=True, help="H.265 RTSP URL, opened once per stream")
    p.add_argument("--model", required=True, help="OpenVINO IR (.xml) of a detection model")
    p.add_argument("--streams-per-gpu", type=int, required=True, help="streams on each GPU")
    p.add_argument("--gpus", nargs="+", required=True, help="OpenVINO GPU devices to use, see list_gpus.py")
    p.add_argument("--streams-per-instance", type=int, default=16,
                   help="streams of a GPU sharing one inference instance (default: 16)")
    p.add_argument("--batch-size", type=int, default=8, help="gvadetect batch-size (default: 8)")
    p.add_argument("--nireq", type=int, default=0, help="gvadetect nireq, 0 = chosen by OpenVINO (default: 0)")
    p.add_argument("--threshold", type=float, default=0.3, help="gvadetect threshold (default: 0.3)")
    p.add_argument("--stats-interval", type=int, default=10, help="seconds between statistics (default: 10)")
    args = p.parse_args()
    args.model = os.path.abspath(args.model)
    if not os.path.isfile(args.model):
        sys.exit(f"model not found: {args.model}")

    ctx = multiprocessing.get_context("spawn")
    # discovery runs in a throwaway process: the main process stays free of GPU contexts
    with ctx.Pool(1) as pool:
        gpus = pool.apply(find_gpus)
    usable = {g["device"]: g for g in gpus if g["va"]}
    unknown = [d for d in args.gpus if d not in usable]
    if unknown:
        sys.exit(f"no usable GPU {' '.join(unknown)} (GPUs with VA H.265 decoding: {' '.join(usable) or 'none'}), "
                 "see list_gpus.py")
    gpus = [usable[d] for d in dict.fromkeys(args.gpus)]

    workers = []
    for n, gpu in enumerate(gpus):
        w = ctx.Process(target=run_gpu, args=(gpu, n * args.streams_per_gpu, args), name=gpu["device"])
        w.start()
        workers.append(w)

    def stop(*_):
        for w in workers:
            if w.is_alive():
                os.kill(w.pid, signal.SIGINT)

    signal.signal(signal.SIGINT, stop)
    signal.signal(signal.SIGTERM, stop)
    for w in workers:
        w.join()
        if w.exitcode:
            log("main", f"{w.name} worker exited with code {w.exitcode}")
    return 1 if any(w.exitcode for w in workers) else 0


if __name__ == "__main__":
    sys.exit(main())
