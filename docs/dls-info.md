# DL Streamer environment diagnostics (proposed utility)

`tools/dls_info.py` is a read-only, Python-standard-library-only diagnostics tool.
It checks executable versions, OpenVINO Python distribution metadata, and the
presence of selected GStreamer elements using `gst-inspect-1.0`.

## Usage

```bash
python3 tools/dls_info.py
python3 tools/dls_info.py --format json --output diagnostics.json
python3 tools/dls_info.py --check-plugins
python3 tools/dls_info.py --plugin gvadetect --plugin gvaclassify --check-plugins
python3 -m unittest discover -s tests -p 'test_dls_info.py' -v
```

`--check-plugins` returns 1 when any selected plugin cannot be inspected;
otherwise it returns 0. Missing dependencies are reported rather than installed.
The default plugin list is illustrative and may need adjustment for a particular
DL Streamer build. The tool does not claim to validate pipeline compatibility,
GPU drivers, or inference functionality. Reports can include system information;
review before sharing publicly.
