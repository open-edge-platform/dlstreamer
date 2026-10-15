# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================

param(
    [string]$Camera = "",
    [int]$EosFrame = 5,
    [string]$CoreName = "RS-frame",
    [switch]$Help
)

if ($Help) {
    Write-Host "Usage: sample_realsense.ps1 [-Camera <identifier>] [-EosFrame <number>] [-CoreName <name>]"
    Write-Host ""
    Write-Host "Parameters:"
    Write-Host "  -Camera    Camera identifier: serial number or device name substring."
    Write-Host "             Leave empty to auto-select when only one device is connected."
    Write-Host "             Use rs-enumerate-devices.exe to list connected cameras."
    Write-Host "  -EosFrame  Frame number treated as EOS (default: 5). Must be greater than 0."
    Write-Host "  -CoreName  Base name for output PCD files (default: RS-frame)."
    Write-Host "             Output files: <CoreName>_XXXXXX.pcd"
    Write-Host "  -Help      Show this help message"
    exit 0
}

if ($EosFrame -le 0) {
    Write-Host "ERROR: -EosFrame must be greater than 0." -ForegroundColor Red
    exit 1
}

if ($CoreName -notmatch '^[a-zA-Z0-9._-]+$') {
    Write-Host "ERROR: Invalid -CoreName. Allowed characters: letters, digits, '.', '-', '_'." -ForegroundColor Red
    exit 1
}

# The pipeline is run through Invoke-Expression, so keep -Camera to characters found in serials and device names.
if ($Camera -notmatch '^[a-zA-Z0-9 ._-]*$') {
    Write-Host "ERROR: Invalid -Camera. Allowed characters: letters, digits, space, '.', '-', '_'." -ForegroundColor Red
    exit 1
}

# Verify gvarealsense element is available
if (-not (Get-Command gst-inspect-1.0.exe -ErrorAction SilentlyContinue)) {
    Write-Host "ERROR: gst-inspect-1.0.exe not found. Make sure GStreamer and DL Streamer are on PATH." -ForegroundColor Red
    exit 1
}
& gst-inspect-1.0.exe gvarealsense *> $null
if ($LASTEXITCODE -ne 0) {
    Write-Host "ERROR: gvarealsense element not found!" -ForegroundColor Red
    Write-Host "Verify with: gst-inspect-1.0.exe gvarealsense" -ForegroundColor Red
    exit 1
}

Write-Host "-------------------------------------------------"
Write-Host "Defined parameters:"
if ($Camera -eq "") {
    Write-Host "            Camera identifier: (auto-select)"
} else {
    Write-Host "            Camera identifier: $Camera"
}
Write-Host "  Frame number treated as EOS: $EosFrame"
Write-Host "        Output file core name: $CoreName"
Write-Host "-------------------------------------------------"

# Build pipeline
$location = "${CoreName}_%06d.pcd"
if ($Camera -eq "") {
    $source = "gvarealsense"
} else {
    $source = "gvarealsense camera=`"$Camera`""
}

$CMD = "gst-launch-1.0.exe $source ! queue ! identity eos-after=$EosFrame ! gvafpscounter ! multifilesink location=`"$location`""

Write-Host ""
Write-Host "=============================================================================="
Write-Host "Running Pipeline:"
Write-Host $CMD
Write-Host "=============================================================================="
Write-Host ""

Invoke-Expression $CMD

if ($LASTEXITCODE -ne 0) {
    Write-Host "[ERROR] Pipeline failed with exit code $LASTEXITCODE" -ForegroundColor Red
    exit $LASTEXITCODE
}

exit 0
