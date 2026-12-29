# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================

param(
	[switch]$Persist
)

Write-Host "`n=== DL Streamer Environment Setup ==="
Write-Host 'Setting environment variables: DLSTREAMER_DIR, GST_PLUGIN_PATH, PATH'

# Resolve DLL directory
$SCRIPT_DIR = Split-Path -Parent $MyInvocation.MyCommand.Definition
$BIN_DIR = Join-Path $SCRIPT_DIR "..\bin"
if (Test-Path $BIN_DIR) {
	$DLL_DIR = (Resolve-Path $BIN_DIR).Path
}
else {
	Write-Host "Error: Could not find DL Streamer DLLs. Please ensure DL Streamer is installed correctly."
	exit 1
}

$DLSTREAMER_ROOT = (Resolve-Path (Join-Path $DLL_DIR "..")).Path
$env:DLSTREAMER_DIR = $DLSTREAMER_ROOT
Write-Host "Set DLSTREAMER_DIR: $DLSTREAMER_ROOT"

# GST_PLUGIN_PATH holds only the plugin loader stubs. The GStreamer plugin scanner loads every DLL
# in GST_PLUGIN_PATH, so it must not point at DLL_DIR, whose DLLs could otherwise pick up
# same-named DLLs from the current directory (see cmake/windows_plugin_stub.cmake).
$PLUGIN_DIR = Join-Path $DLL_DIR "gstreamer-1.0"
if (-Not (Test-Path $PLUGIN_DIR)) {
	Write-Host "Error: Could not find DL Streamer plugins in $PLUGIN_DIR. Please ensure DL Streamer is installed correctly."
	exit 1
}
$env:GST_PLUGIN_PATH = $PLUGIN_DIR
Write-Host "Set GST_PLUGIN_PATH: $PLUGIN_DIR"

$envMsvcX64 = [Environment]::GetEnvironmentVariable('GSTREAMER_1_0_ROOT_MSVC_X86_64', 'Machine').TrimEnd('\')
If (-Not $envMsvcX64) {
	Write-Host "Error: GSTREAMER_1_0_ROOT_MSVC_X86_64 environment variable is not set. Please ensure GStreamer is installed correctly."
	exit 1
}
$GSTREAMER_BIN_DIR = "$envMsvcX64\bin"

# Prepend DLL_DIR and GSTREAMER_BIN_DIR to PATH (move to front if already present)
$pathEntries = $env:PATH -split ';' | Where-Object { $_ -and $_ -ne $DLL_DIR -and $_ -ne $GSTREAMER_BIN_DIR }
$env:PATH = (@($DLL_DIR, $GSTREAMER_BIN_DIR) + $pathEntries) -join ';'
Write-Host "Prepended to Path: $DLL_DIR"
Write-Host "Prepended to Path: $GSTREAMER_BIN_DIR"

# On Windows the DLL search order checks several locations BEFORE PATH, so a
# same-named DLL in one of them is loaded instead of the copy in DLL_DIR.
# Warn if any DL Streamer DLL is shadowed by a copy in System32, the Windows
# directory, or the KnownDLLs list (all of which take precedence over PATH).
$ourDlls = Get-ChildItem -Path $DLL_DIR -Filter '*.dll' -File -ErrorAction SilentlyContinue
if ($ourDlls) {
	$systemDirs = @("$env:SystemRoot\System32", "$env:SystemRoot")

	# VC++ runtime DLLs are intentionally provided by the system, ignore them.
	$vcRuntimePattern = '^(msvcp\d|msvcr\d|vcruntime\d|concrt\d)'

	$knownDlls = @()
	try {
		$kd = Get-ItemProperty -Path 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\KnownDLLs' -ErrorAction Stop
		$knownDlls = $kd.PSObject.Properties |
			Where-Object { $_.Value -is [string] -and $_.Value -match '\.dll$' } |
			ForEach-Object { $_.Value.ToLower() }
	}
	catch {}

	$shadowed = foreach ($dll in $ourDlls) {
		if ($dll.Name -match $vcRuntimePattern) {
			continue
		}
		if ($knownDlls -contains $dll.Name.ToLower()) {
			"$($dll.Name)  ->  always loaded from System32 (KnownDLL, cannot be overridden by PATH)"
			continue
		}
		foreach ($dir in $systemDirs) {
			$candidate = Join-Path $dir $dll.Name
			if (Test-Path $candidate) {
				"$($dll.Name)  ->  $candidate"
				break
			}
		}
	}

	if ($shadowed) {
		Write-Host "`nWarning: the following DL Streamer DLLs are shadowed by higher-priority copies:" -ForegroundColor Yellow
		$shadowed | ForEach-Object { Write-Host "  $_" -ForegroundColor Yellow }
		Write-Host "These copies take precedence over PATH and may be loaded instead of the ones in:" -ForegroundColor Yellow
		Write-Host "  $DLL_DIR" -ForegroundColor Yellow
		Write-Host "Please consider removing or renaming the shadowing copies to avoid runtime errors." -ForegroundColor Yellow
	}
}

if ($Persist) {
	Write-Host "Persisting environment variables to user scope..."
	[Environment]::SetEnvironmentVariable('DLSTREAMER_DIR', $DLSTREAMER_ROOT, [System.EnvironmentVariableTarget]::User)
	[Environment]::SetEnvironmentVariable('GST_PLUGIN_PATH', $PLUGIN_DIR, [System.EnvironmentVariableTarget]::User)
	$userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
	$userEntries = $userPath -split ';' | Where-Object { $_ -and $_ -ne $DLL_DIR -and $_ -ne $GSTREAMER_BIN_DIR }
	$newUserPath = (@($DLL_DIR, $GSTREAMER_BIN_DIR) + $userEntries) -join ';'
	[Environment]::SetEnvironmentVariable('Path', $newUserPath, [System.EnvironmentVariableTarget]::User)
}

# Check if gvadetect element is available
if (Test-Path "$env:LOCALAPPDATA\Microsoft\Windows\INetCache\gstreamer-1.0\registry.x86_64-msvc.bin") {
	Write-Host "Clearing existing GStreamer cache"
	Remove-Item "$env:LOCALAPPDATA\Microsoft\Windows\INetCache\gstreamer-1.0\registry.x86_64-msvc.bin"
}
Write-Host "Generating GStreamer cache. It may take up to a few minutes. Please wait for a moment..."
$output = & gst-inspect-1.0.exe gvadetect 2>&1
if ($LASTEXITCODE -ne 0 -or $output -match "No such element or plugin") {
	Write-Host "Error: Failed to find gvadetect element."
	Write-Host $output
	Write-Host "Please try updating GPU/NPU drivers and rebooting the system."
	Write-Host "Optionally run the command to debug plugin loading:"
	Write-Host "  `$env:GST_DEBUG=`"GST_PLUGIN_LOADING:5,GST_REGISTRY:5`"; `$env:GST_DEBUG_FILE=`"gst-plugin-loading-%p.log`"; gst-inspect-1.0 gvadetect"
	exit 1
}
else {
	Write-Host "DLStreamer is properly configured for this session."
}
