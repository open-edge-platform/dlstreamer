# RealSense Depth Camera Sample (gst-launch command line)

This sample demonstrates how to capture point cloud data from a RealSense Depth Camera on Windows using DL Streamer's `gvarealsense` element.

## Prerequisites

### RealSense SDK 2.0

Download the RealSense SDK 2.0 for Windows from the official releases: <https://github.com/realsenseai/librealsense/releases>
- `rs-enumerate-devices.exe` is enough to list connected cameras and their serial numbers.
- To build DL Streamer with RealSense support from source, you need the full SDK (`RealSense.SDK-WIN10-*.exe`), which provides the headers, import library and `realsense2.dll`. The build script installs it for you when run with `-enableRealSense`; when invoking CMake directly, pass `-DENABLE_REALSENSE=ON -DREALSENSE_SDK_DIR=<path-to-sdk>`. `realsense2.dll` is copied next to the `gvarealsense` plugin during the build.

Verify that the `gvarealsense` element is installed:

```PowerShell
gst-inspect-1.0.exe gvarealsense
```

## Finding Your Camera

Use `rs-enumerate-devices.exe` to list connected cameras and their serial numbers:

```PowerShell
& ".\rs-enumerate-devices.exe" -s
```

Or use `rs-enumerate-devices.exe` from the SDK:

```PowerShell
& "$env:USERPROFILE\Documents\RealSense SDK 2.0\tools\rs-enumerate-devices.exe" -s
```

Sample output:

```
Device Name                    Serial Number       Firmware Version
Intel RealSense D415            725112060411        05.12.02.100
```

Copy the serial number you want to use (e.g., `725112060411`).

## Usage

```PowerShell
.\sample_realsense.ps1 [-Camera <serial-or-name>] [-EosFrame <number>] [-CoreName <name>]
```

### Parameters

| Parameter | Default | Description |
|-----------|---------|-------------|
| `-Camera` | (empty) | Camera serial number, or a device name substring that matches exactly one connected camera. Leave empty to auto-select when only one camera is connected. |
| `-EosFrame` | `5` | Frame number treated as EOS. Pipeline stops after this many frames. Must be greater than 0. |
| `-CoreName` | `RS-frame` | Base name for output PCD files. Final name: `<CoreName>_XXXXXX.pcd` (6-digit frame number). Allowed characters: letters, digits, `.`, `-`, `_`. |
| `-Help` | | Show help message. |

## Examples

- Single camera connected (auto-select), 5 frames:
```PowerShell
.\sample_realsense.ps1
```

- Select camera by serial number, capture 20 frames:
```PowerShell
.\sample_realsense.ps1 -Camera 725112060411 -EosFrame 20
```

- Custom output name:
```PowerShell
.\sample_realsense.ps1 -Camera 725112060411 -CoreName MyCapture
```

- Select by device name substring:
```PowerShell
.\sample_realsense.ps1 -Camera "D415"
```

## Direct gst-launch usage

```PowerShell
gst-launch-1.0.exe gvarealsense camera="725112060411" ! queue ! identity eos-after=10 ! gvafpscounter ! multifilesink location="RS-frame_%06d.pcd"
```

## Pipeline Elements

- `gvarealsense` — source element for RealSense camera
- `queue` — buffering element for thread decoupling
- `identity eos-after=N` — limits the frame count; pipeline stops after N frames
- `gvafpscounter` — displays frame rate statistics
- `multifilesink` — saves each frame as a separate PCD file

## Output

Each captured frame is written to a separate PCD (Point Cloud Data) ASCII file:

```
RS-frame_000000.pcd
RS-frame_000001.pcd
...
```

**Note:** RealSense depth cameras generate substantial data (tens of MB/s). Each PCD file can be several megabytes. Ensure adequate disk space before long captures.

## Stopping the Pipeline

The pipeline automatically stops after `-EosFrame` frames. You can also press **Ctrl+C** to stop it manually.

## Troubleshooting

### No RealSense devices found

**Error:** `No RealSense devices found` in logs

**Solution:**
- Connect the camera to a USB 3.0+ port
- Run `rs-enumerate-devices.exe` to confirm the OS sees the camera
- Update the camera firmware using `rs-fw-update.exe` from the SDK
