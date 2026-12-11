# Debugging Hints

## GStreamer Crash Diagnostics

GStreamer does not write a core dump itself. `GST_DEBUG` records framework and element logs, while DOT dumps describe pipeline topology/state; neither is a process core dump. On Linux, core creation is controlled by the process core-size limit and the host's `/proc/sys/kernel/core_pattern`, which containers share with the host.

`gst-launch-1.0` does install its own SIGSEGV handler: it prints `Caught SIGSEGV` and then spins waiting for a debugger, so no core is written and the process hangs until it is killed. Pass `-f` (`--no-fault`) so the crash reaches the kernel.

For a Docker reproduction, preserve logs and any file-based core outside the container:

```bash
mkdir -p crash-dumps logs/dot
docker run --init --rm \
  --ulimit core=-1 \
  --mount "type=bind,src=$PWD/crash-dumps,dst=/cores" \
  --mount "type=bind,src=$PWD/logs,dst=/logs" \
  --workdir /cores \
  -e GST_DEBUG='*:2' \
  -e GST_DEBUG_NO_COLOR=1 \
  -e GST_DEBUG_FILE=/logs/gstreamer.log \
  -e GST_DEBUG_DUMP_DOT_DIR=/logs/dot \
  <image> \
  timeout -k 5 --signal=TERM 15 gst-launch-1.0 -f <pipeline> < /dev/null
```

Replace `<image>` and `<pipeline>` with the failing command. The bind mounts survive `--rm`. DOT files are only produced when the application/framework emits graph dumps; they help inspect pipeline state but do not capture a crash. `GST_DEBUG='*:2'` is a low-noise starting point; increase the level or enable specific categories if more detail is needed. GStreamer logs can contain paths and other sensitive context.

Where the core goes depends on the host's `cat /proc/sys/kernel/core_pattern`:

- **Plain file name or path:** the core is written inside the container; `--ulimit core=-1` and the writable `/cores` working directory keep a relative core file on the bind mount.
- **`|/usr/share/apport/apport ...` (Ubuntu default):** nothing appears in the container. The host writes a `.crash` report to `/var/crash/`, readable only by the host user whose UID matches the container user; extract the core with `apport-unpack <report> <dir>`.
- **`|.../systemd-coredump ...`:** on the host, use `coredumpctl list`, `coredumpctl info <host-pid>`, and `coredumpctl dump <host-pid> --output=core`.

Core dumps can be very large and may contain video frames, model data, or credentials; restrict access and remove them when no longer needed.

Running the reproducer under GDB does not depend on the host's `core_pattern` and gives both a backtrace and a core on the bind mount. The stock DL Streamer image does not include GDB; add it in a derived diagnostic image or a throwaway `--user root` container rather than the production image:

```bash
gdb --batch \
  -ex run \
  -ex 'thread apply all bt full' \
  -ex 'generate-core-file /cores/core' \
  --args gst-launch-1.0 <pipeline>
```

GDB sees the signal before the `gst-launch-1.0` handler, so `-f` is not needed here. Without debug symbols the backtrace still names GStreamer functions but has no line numbers.
