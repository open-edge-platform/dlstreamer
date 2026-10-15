#Requires -RunAsAdministrator
# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
param(
	[switch]$useInternalProxy,
	[switch]$buildInstaller,
	[switch]$installerSkipCompression,
	[string]$installerCodeSignScript,
	[switch]$setEnv,
	# Build the RoboSense LiDAR backend (g3dlidar_robosense.dll) for g3dlidarsrc.
	# OFF by default so a plain local script run stays lean; CI passes this switch
	# so the shipped installer includes the backend.
	[switch]$enableLidarRobosense,
	# Build the C++ unit tests (tests/unit_tests). OFF by default; CI passes this
	# switch to run ctest. Test binaries are excluded from the installer.
	[switch]$enableTests,
	# Build the gvarealsense element. Installs the RealSense SDK 2.0 if it is missing
	# or not the required version.
	[switch]$enableRealSense
)

$GSTREAMER_VERSION = "1.28.8"
$OPENVINO_NIGHTLY_VERSION = "2026.5.0.0.dev20261030"
$PYTHON_VERSION = "3.12.7"
$REALSENSE_VERSION = "2.58.4"
$REALSENSE_VERSION_FULL = "2.58.4.10922"
$OPENVINO_DEST_FOLDER = "$env:LOCALAPPDATA\Programs\openvino"
$GSTREAMER_DEST_FOLDER = "$env:ProgramFiles\gstreamer\1.0\msvc_x86_64"
$DLSTREAMER_TMP = "$env:TEMP\dlstreamer_tmp"
$DLSTREAMER_SRC_LOCATION = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))
$GSTANALYTICS_PATCH_SCRIPT = Join-Path $DLSTREAMER_SRC_LOCATION "dependencies\windows\install_gstanalytics_patch.ps1"
$GSTANALYTICS_BUILD_SCRIPT = Join-Path $DLSTREAMER_SRC_LOCATION "dependencies\windows\build_gstanalytics_zip.ps1"
$GSTANALYTICS_ZIP = Join-Path $DLSTREAMER_SRC_LOCATION "dependencies\windows\gstanalytics.zip"

if ($useInternalProxy) {
	$env:HTTP_PROXY = "http://proxy-dmz.intel.com:911"
	$env:HTTPS_PROXY = "http://proxy-dmz.intel.com:912"
	$env:NO_PROXY = ""
	Write-Host "Proxy set:"
	Write-Host "- HTTP_PROXY = $env:HTTP_PROXY"
	Write-Host "- HTTPS_PROXY = $env:HTTPS_PROXY"
	Write-Host "- NO_PROXY = $env:NO_PROXY"
}
else {
	Write-Host "No proxy set"
}

if (-Not (Test-Path $DLSTREAMER_TMP)) {
	mkdir $DLSTREAMER_TMP
}

function Update-Path {
	$env:PATH = [Environment]::GetEnvironmentVariable("Path", "Machine") + ";" + [Environment]::GetEnvironmentVariable("Path", "User")
}

function Install-WinGet {
	# Install or repair the WinGet CLI via the Microsoft.WinGet.Client module.
	$progressPreference = 'silentlyContinue'
	Install-PackageProvider -Name NuGet -Force | Out-Null
	Install-Module -Name Microsoft.WinGet.Client -Force -Repository PSGallery | Out-Null
	Write-Host "Using Repair-WinGetPackageManager cmdlet to bootstrap WinGet..."
	Repair-WinGetPackageManager -AllUsers
	Update-Path
}

function Test-WinGetSourceHealthy {
	# Probe the source with an actual query. A broken source fails with 0x8a15000f /
	# "Failed when opening source(s)", while a healthy source does not.
	if (-Not (Get-Command winget -ErrorAction SilentlyContinue)) {
		return $false
	}
	$output = winget search --id Git.Git --source winget --accept-source-agreements --disable-interactivity 2>&1
	return (($output | Out-String) -notmatch '0x8a15000f|Failed when opening source')
}

function Repair-WinGetSource {
	if (Test-WinGetSourceHealthy) {
		return $true
	}

	Write-Host "WinGet source error detected - reinstalling WinGet..."
	Install-WinGet
	winget source reset --force 2>&1 | Out-Host
	winget source update 2>&1 | Out-Host
	if (Test-WinGetSourceHealthy) {
		return $true
	}

	Write-Host "Warning: WinGet sources are still unhealthy after reinstall; package steps may fail."
	return $false
}

function Test-PythonInstalled {
	$pythonCmd = Get-Command python -ErrorAction SilentlyContinue
	if (-Not $pythonCmd) {
		return $false
	}
	# The Microsoft Store "App execution alias" installs a stub python.exe under
	# WindowsApps that only prints "Python was not found; run without arguments to
	# install from the Microsoft Store..." instead of running Python. Treat it as
	# not installed.
	if ($pythonCmd.Source -and $pythonCmd.Source -like "*\WindowsApps\*") {
		return $false
	}
	# Verify python actually runs and reports a real version.
	try {
		$versionOutput = & python --version 2>&1
		if ($LASTEXITCODE -ne 0) {
			return $false
		}
		return ($versionOutput -match 'Python\s+\d+\.\d+\.\d+')
	}
	catch {
		return $false
	}
}

function Write-Section {
	param(
		[string]$Message,
		[int]$Width = 120
	)
	$totalPadding = $Width - $Message.Length - 2
	if ($totalPadding -lt 0) {
		Write-Host $Message
		return
	}
	$leftPad = [Math]::Floor($totalPadding / 2.0)
	$rightPad = [Math]::Ceiling($totalPadding / 2.0)
	$line = ("#" * $leftPad) + " " + $Message + " " + ("#" * $rightPad)
	Write-Host $line
}

function Invoke-DownloadFile {
	param(
		[string]$Uri,
		[string]$OutFile,
		[string]$UserAgent
	)
	if (Test-Path $OutFile) {
		Write-Host "Using cached: $OutFile"
		return
	}
	$tempFile = "$OutFile.downloading"
	if (Test-Path $tempFile) {
		Remove-Item -Path $tempFile -Force
	}
	try {
		$params = @{ Uri = $Uri; OutFile = $tempFile }
		if ($UserAgent) { $params.UserAgent = $UserAgent }
		Invoke-WebRequest @params
		Move-Item -Path $tempFile -Destination $OutFile -Force
	}
	catch {
		if (Test-Path $tempFile) {
			Remove-Item -Path $tempFile -Force
		}
		throw "Download failed for ${Uri}: $_"
	}
}

# Inno uninstall key of GStreamer 1.28+.
$GSTREAMER_INNO_UNINSTALL_KEY = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\c20a66dc-b249-4e6d-a68a-d0f836b2b3cf_is1"
# GStreamer Inno setup type to install and to require. "debug" is the complete
# set (runtime + devel + debug)
$GSTREAMER_SETUP_TYPE = "debug"

function Get-GStreamerSetupType {
	$setupType = (Get-ItemProperty -Path $GSTREAMER_INNO_UNINSTALL_KEY -Name "Inno Setup: Setup Type" -ErrorAction SilentlyContinue)."Inno Setup: Setup Type"
	if ($setupType) {
		return $setupType.Trim().ToLowerInvariant()
	}
	return $null
}

function Uninstall-GStreamer {
	$installDir = (Get-ItemProperty -Path "HKLM:\SOFTWARE\GStreamer1.0\x86_64" -Name "InstallDir" -ErrorAction SilentlyContinue).InstallDir

	# Check if this is an Inno installation (GStreamer 1.28+)
	$quietUninstall = (Get-ItemProperty -Path $GSTREAMER_INNO_UNINSTALL_KEY -Name "QuietUninstallString" -ErrorAction SilentlyContinue).QuietUninstallString

	if ($quietUninstall) {
		Write-Host "Uninstalling GStreamer (Inno)..."
		if ($quietUninstall -match '^"([^"]+)"\s*(.*)$') {
			$process = Start-Process -Wait -PassThru -FilePath $Matches[1] -ArgumentList $Matches[2]
			if ($process.ExitCode -ne 0) {
				Write-Host "GStreamer uninstall returned exit code: $($process.ExitCode)"
			}
		}
		else {
			Write-Host "Could not parse QuietUninstallString: $quietUninstall"
		}
		# Workaround: GStreamer 1.28.1 uninstaller does not remove registry entries
		if (Test-Path "HKLM:\SOFTWARE\GStreamer1.0\x86_64") {
			Remove-Item -Path "HKLM:\SOFTWARE\GStreamer1.0\x86_64" -Recurse -Force
			Write-Host "Removed GStreamer registry entries"
		}
	}
	else {
		Write-Host "Uninstalling GStreamer (MSI)..."
		try {
			$installer = New-Object -ComObject "WindowsInstaller.Installer"
			foreach ($upgradeCode in @("{c20a66dc-b249-4e6d-a68a-d0f836b2b3cf}", "{49c4a3aa-249f-453c-b82e-ecd05fac0693}")) {
				$products = $installer.RelatedProducts($upgradeCode)
				if ($products) {
					foreach ($productCode in $products) {
						$result = Start-Process -Wait -PassThru -FilePath "msiexec" -ArgumentList "/x", $productCode, "/qn", "/norestart"
						if ($result.ExitCode -ne 0 -and $result.ExitCode -ne 1605) {
							Write-Host "MSI uninstall returned exit code: $($result.ExitCode)"
						}
					}
				}
			}
			[System.Runtime.Interopservices.Marshal]::ReleaseComObject($installer) | Out-Null
		}
		catch {
			Write-Host "Error during MSI uninstall: $_"
		}
	}

	# Remove install folder if anything is left over
	if ($installDir -and (Test-Path $installDir)) {
		Remove-Item -LiteralPath $installDir -Recurse -Force -ErrorAction SilentlyContinue
		Write-Host "Removed GStreamer install folder: $installDir"
	}
}

# ============================================================================
# WinGet
# ============================================================================
if (-Not (Get-Command winget -errorAction SilentlyContinue)) {
	Write-Section "Installing WinGet"
	Install-WinGet
}
else {
	Write-Section "WinGet already installed"
}
Repair-WinGetSource | Out-Null
Write-Section "Done"

# ============================================================================
# VS BuildTools, vcpkg and Windows SDK
# ============================================================================
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vsInstaller = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vs_installer.exe"
$vsInstalled = $false
$vsPath = ""
if (Test-Path $vswhere) {
	# Check if all required components are installed
	$vsPath = & $vswhere -latest -products * -version "[18.0,)" -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 Microsoft.VisualStudio.ComponentGroup.NativeDesktop.Core Microsoft.VisualStudio.Component.Vcpkg Microsoft.VisualStudio.Component.Windows11SDK.26100 -property installationPath
	if ($vsPath) {
		$vsInstalled = $true
	}
}

if (-Not $vsInstalled) {
	Write-Section "Installing VS BuildTools with vcpkg and Windows SDK"
	Invoke-DownloadFile -OutFile "$DLSTREAMER_TMP\vs_buildtools.exe" -Uri "https://aka.ms/vs/stable/vs_buildtools.exe"
	$process = Start-Process -Wait -PassThru -FilePath "$DLSTREAMER_TMP\vs_buildtools.exe" -ArgumentList "--quiet", "--wait", "--norestart", "--add", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "--add", "Microsoft.VisualStudio.ComponentGroup.NativeDesktop.Core", "--add", "Microsoft.VisualStudio.Component.Vcpkg", "--add", "Microsoft.VisualStudio.Component.Windows11SDK.26100"
	# VS returns 3010 when installation is successful but requires restart, treat it as success
	if ($process.ExitCode -ne 0 -and $process.ExitCode -ne 3010) {
		Write-Error "VS BuildTools installation failed with exit code: $($process.ExitCode)"
	}
	Update-Path
	$vsPath = & $vswhere -latest -products * -version "[18.0,)" -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 Microsoft.VisualStudio.ComponentGroup.NativeDesktop.Core Microsoft.VisualStudio.Component.Vcpkg Microsoft.VisualStudio.Component.Windows11SDK.26100 -property installationPath
}
else {
	Write-Section "Updating VS BuildTools"
	$process = Start-Process -Wait -PassThru -FilePath $vsInstaller -ArgumentList "update", "--installPath", "`"$vsPath`"", "--quiet", "--norestart"
	if ($process.ExitCode -ne 0 -and $process.ExitCode -ne 3010) {
		Write-Error "VS BuildTools update returned exit code: $($process.ExitCode)"
	}
}
Write-Section "Done"

# ============================================================================
# GStreamer
# ============================================================================
$GSTREAMER_NEEDS_INSTALL = $false

try {
	$regPath = "HKLM:\SOFTWARE\GStreamer1.0\x86_64"
	$regInstallDir = (Get-ItemProperty -Path $regPath -Name "InstallDir" -ErrorAction SilentlyContinue).InstallDir
	$regVersion = (Get-ItemProperty -Path $regPath -Name "Version" -ErrorAction SilentlyContinue).Version

	if ($regInstallDir -and $regVersion) {
		Write-Host "GStreamer found in registry - InstallDir: $regInstallDir, Version: $regVersion"
		$GSTREAMER_DEST_FOLDER = $regInstallDir.TrimEnd('\')

		# Check for conflicting architectures
		$envMsvcX64 = [Environment]::GetEnvironmentVariable('GSTREAMER_1_0_ROOT_MSVC_X86_64', 'Machine')

		if ($envMsvcX64 -and ($envMsvcX64.TrimEnd('\') -ne $GSTREAMER_DEST_FOLDER)) {
			Write-Host "Warning: GSTREAMER_1_0_ROOT_MSVC_X86_64 points to unexpected location: $envMsvcX64"
		}
		$conflictingArchs = @()
		if ([Environment]::GetEnvironmentVariable('GSTREAMER_1_0_ROOT_MSVC_X86', 'Machine')) {
			$conflictingArchs += 'msvc_x86'
		}
		if ([Environment]::GetEnvironmentVariable('GSTREAMER_1_0_ROOT_MINGW_X86_64', 'Machine')) {
			$conflictingArchs += 'mingw_x86_64'
		}
		if ([Environment]::GetEnvironmentVariable('GSTREAMER_1_0_ROOT_MINGW_X86', 'Machine')) {
			$conflictingArchs += 'mingw_x86'
		}
		if ($conflictingArchs.Count -gt 0) {
			Write-Host "Warning: Found conflicting GStreamer architectures: $($conflictingArchs -join ', ')"
			Write-Host "Multiple GStreamer architectures may cause conflicts. Only msvc_x86_64 is supported."
		}

		if ($regVersion -ne $GSTREAMER_VERSION) {
			Write-Host "GStreamer version mismatch - installed: $regVersion, required: $GSTREAMER_VERSION"
			Uninstall-GStreamer
			$GSTREAMER_NEEDS_INSTALL = $true
			$GSTREAMER_DEST_FOLDER = "$env:ProgramFiles\gstreamer\1.0\msvc_x86_64"
		}
		else {
			# Verify installation directory structure exists
			if (-Not (Test-Path $GSTREAMER_DEST_FOLDER)) {
				Write-Host "GStreamer installation incomplete - $GSTREAMER_DEST_FOLDER not found - reinstallation needed"
				$GSTREAMER_NEEDS_INSTALL = $true
			}
			else {
				# The version matches, but the install may still be runtime-only.
				$gstSetupType = Get-GStreamerSetupType
				if ($gstSetupType -eq $GSTREAMER_SETUP_TYPE) {
					Write-Host "GStreamer version $regVersion verified (matches required $GSTREAMER_VERSION, setup type: $gstSetupType)"
					$GSTREAMER_NEEDS_INSTALL = $false
				}
				else {
					if ($gstSetupType) {
						Write-Host "GStreamer $regVersion was installed with setup type '$gstSetupType' - '$GSTREAMER_SETUP_TYPE' is required to build DL Streamer"
					}
					else {
						Write-Host "GStreamer $regVersion setup type could not be read from $GSTREAMER_INNO_UNINSTALL_KEY - assuming it is incomplete"
					}
					Write-Host "Reinstalling GStreamer with /TYPE=$GSTREAMER_SETUP_TYPE"
					Uninstall-GStreamer
					$GSTREAMER_NEEDS_INSTALL = $true
					$GSTREAMER_DEST_FOLDER = "$env:ProgramFiles\gstreamer\1.0\msvc_x86_64"
				}
			}
		}
	}
	else {
		Write-Host "GStreamer not found in registry - installation needed"
		$GSTREAMER_NEEDS_INSTALL = $true
		$GSTREAMER_DEST_FOLDER = "$env:ProgramFiles\gstreamer\1.0\msvc_x86_64"
	}
}
catch {
	Write-Host "GStreamer registry check failed - assuming not installed"
	$GSTREAMER_NEEDS_INSTALL = $true
	$GSTREAMER_DEST_FOLDER = "$env:ProgramFiles\gstreamer\1.0\msvc_x86_64"
}

if ($GSTREAMER_NEEDS_INSTALL) {
	Write-Section "Installing GStreamer ${GSTREAMER_VERSION} (Inno)"
	$GSTREAMER_INSTALLER = "${DLSTREAMER_TMP}\gstreamer-1.0-msvc-x86_64-${GSTREAMER_VERSION}.exe"
	Write-Host "Downloading GStreamer installer..."
	Invoke-DownloadFile -UserAgent "curl/8.5.0" -OutFile $GSTREAMER_INSTALLER -Uri "https://gstreamer.freedesktop.org/data/pkg/windows/${GSTREAMER_VERSION}/msvc/gstreamer-1.0-msvc-x86_64-${GSTREAMER_VERSION}.exe"

	Write-Host "Installing GStreamer..."
	$process = Start-Process -Wait -PassThru -FilePath $GSTREAMER_INSTALLER -ArgumentList "/SILENT", "/LOG", "/TYPE=$GSTREAMER_SETUP_TYPE", "/ALLUSERS"
	if ($process.ExitCode -ne 0) {
		Write-Error "GStreamer installation failed with exit code: $($process.ExitCode)"
	}

	# Re-read registry to get actual install location
	$regInstallDir = (Get-ItemProperty -Path "HKLM:\SOFTWARE\GStreamer1.0\x86_64" -Name "InstallDir" -ErrorAction SilentlyContinue).InstallDir
	if ($regInstallDir) {
		$GSTREAMER_DEST_FOLDER = $regInstallDir.TrimEnd('\')
	}
	Write-Section "GStreamer installation completed"
}
else {
	Write-Section "GStreamer ${GSTREAMER_VERSION} already installed"
}

# Whichever path we took, the install has to be the complete one.
$gstSetupType = Get-GStreamerSetupType
if ($gstSetupType -ne $GSTREAMER_SETUP_TYPE) {
	$reportedSetupType = if ($gstSetupType) { "'$gstSetupType'" } else { "unknown" }
	Write-Error "GStreamer at $GSTREAMER_DEST_FOLDER has setup type $reportedSetupType instead of '$GSTREAMER_SETUP_TYPE' - reinstall GStreamer ${GSTREAMER_VERSION} with /TYPE=$GSTREAMER_SETUP_TYPE"
	exit 1
}
Write-Host "GStreamer setup type: $gstSetupType"

# ============================================================================
# OpenVINO
# ============================================================================
# NOTE: only the OpenVINO GenAI nightly archive is installed (no stable
# release fallback). The archive's own runtime/version.txt uses a different
# version scheme (e.g. "2026.5.0-23642-<hash>") than $OPENVINO_NIGHTLY_VERSION
# (the PEP440-style dev version used in the download URL/filename), so the
# two can't be compared directly; instead, a marker file recording the exact
# nightly version we installed is used to decide whether a reinstall is needed.
$OPENVINO_VERSION_MARKER = "$OPENVINO_DEST_FOLDER\.nightly_version"
$OPENVINO_NEEDS_INSTALL = $true
if (-Not (Test-Path "$OPENVINO_DEST_FOLDER\setupvars.ps1")) {
	Write-Host "OpenVINO not found - installation needed"
	$OPENVINO_NEEDS_INSTALL = $true
}
else {
	Write-Host "OpenVINO found in folder $OPENVINO_DEST_FOLDER"

	if (Test-Path $OPENVINO_VERSION_MARKER) {
		$INSTALLED_NIGHTLY_VERSION = (Get-Content $OPENVINO_VERSION_MARKER -First 1).Trim()
		if ($INSTALLED_NIGHTLY_VERSION -eq $OPENVINO_NIGHTLY_VERSION) {
			Write-Host "OpenVINO GenAI nightly $INSTALLED_NIGHTLY_VERSION verified - matches required $OPENVINO_NIGHTLY_VERSION"
			$OPENVINO_NEEDS_INSTALL = $false
		}
		else {
			Write-Host "OpenVINO nightly version mismatch - installed: $INSTALLED_NIGHTLY_VERSION, required: $OPENVINO_NIGHTLY_VERSION"
			$OPENVINO_NEEDS_INSTALL = $true
		}
	}
	else {
		$OPENVINO_NEEDS_INSTALL = $true
	}
}

if ($OPENVINO_NEEDS_INSTALL) {
	Write-Section "Installing OpenVINO GenAI nightly ${OPENVINO_NIGHTLY_VERSION}"

	# Remove existing OpenVINO installation if present
	if (Test-Path "${OPENVINO_DEST_FOLDER}") {
		Write-Host "Removing existing OpenVINO installation..."
		Remove-Item -LiteralPath "${OPENVINO_DEST_FOLDER}" -Recurse -Force
	}

	$OPENVINO_INSTALLER = "${DLSTREAMER_TMP}\openvino_genai_windows_${OPENVINO_NIGHTLY_VERSION}_x86_64.zip"
	Write-Host "Downloading OpenVINO GenAI nightly ${OPENVINO_NIGHTLY_VERSION}..."
	Invoke-DownloadFile -OutFile $OPENVINO_INSTALLER -Uri "https://storage.openvinotoolkit.org/repositories/openvino_genai/packages/nightly/${OPENVINO_NIGHTLY_VERSION}/openvino_genai_windows_${OPENVINO_NIGHTLY_VERSION}_x86_64.zip"

	Write-Host "Extracting OpenVINO GenAI nightly ${OPENVINO_NIGHTLY_VERSION}..."
	# The archive's top-level folder is named after the nightly version with
	# no extra suffix (matches the downloaded zip's filename stem).
	$EXTRACTED_FOLDER = "$env:TEMP\openvino_genai_windows_${OPENVINO_NIGHTLY_VERSION}_x86_64"
	if (Test-Path $EXTRACTED_FOLDER) {
		Remove-Item -LiteralPath $EXTRACTED_FOLDER -Recurse -Force
	}
	Expand-Archive -Path $OPENVINO_INSTALLER -DestinationPath "$env:TEMP" -Force
	if (Test-Path $EXTRACTED_FOLDER) {
		$OPENVINO_PARENT = Split-Path $OPENVINO_DEST_FOLDER -Parent
		if (-Not (Test-Path $OPENVINO_PARENT)) {
			New-Item -ItemType Directory -Path $OPENVINO_PARENT -Force | Out-Null
		}
		Move-Item -Path $EXTRACTED_FOLDER -Destination $OPENVINO_DEST_FOLDER -Force
		Set-Content -Path $OPENVINO_VERSION_MARKER -Value $OPENVINO_NIGHTLY_VERSION
	}
	Write-Section "Done"
}
else {
	Write-Section "OpenVINO GenAI nightly ${OPENVINO_NIGHTLY_VERSION} already installed"
}

# ============================================================================
# RealSense SDK (only with -enableRealSense)
# ============================================================================
# The SDK installer is a per-user Inno setup: it registers under HKCU and installs
# to %USERPROFILE%\Documents\RealSense SDK 2.0 by default.
$REALSENSE_INNO_UNINSTALL_KEY = "HKCU:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{50E29F98-356B-4206-AA5F-A7A66AAC7EF6}_is1"

function Get-RealSenseInstallDir {
	$appPath = (Get-ItemProperty -Path $REALSENSE_INNO_UNINSTALL_KEY -Name "Inno Setup: App Path" -ErrorAction SilentlyContinue)."Inno Setup: App Path"
	if ($appPath) {
		return $appPath.TrimEnd('\')
	}
	return $null
}

function Uninstall-RealSense {
	$quietUninstall = (Get-ItemProperty -Path $REALSENSE_INNO_UNINSTALL_KEY -Name "QuietUninstallString" -ErrorAction SilentlyContinue).QuietUninstallString
	if ($quietUninstall -match '^"([^"]+)"\s*(.*)$') {
		Write-Host "Uninstalling RealSense SDK..."
		$process = Start-Process -Wait -PassThru -FilePath $Matches[1] -ArgumentList $Matches[2]
		if ($process.ExitCode -ne 0) {
			Write-Host "RealSense SDK uninstall returned exit code: $($process.ExitCode)"
		}
	}
	elseif ($quietUninstall) {
		Write-Host "Could not parse QuietUninstallString: $quietUninstall"
	}
}

if ($enableRealSense) {
	$REALSENSE_NEEDS_INSTALL = $true
	$rsVersion = (Get-ItemProperty -Path $REALSENSE_INNO_UNINSTALL_KEY -Name "DisplayVersion" -ErrorAction SilentlyContinue).DisplayVersion
	$REALSENSE_DEST_FOLDER = Get-RealSenseInstallDir
	if (-Not $rsVersion) {
		Write-Host "RealSense SDK not found in registry - installation needed"
	}
	elseif ($rsVersion -ne $REALSENSE_VERSION_FULL) {
		Write-Host "RealSense SDK version mismatch - installed: $rsVersion, required: $REALSENSE_VERSION_FULL"
		Uninstall-RealSense
	}
	elseif (-Not (Test-Path "$REALSENSE_DEST_FOLDER\include\librealsense2\rs.hpp")) {
		# Same version, but installed without the developer component (headers and import library).
		Write-Host "RealSense SDK $rsVersion at $REALSENSE_DEST_FOLDER has no development files - reinstallation needed"
		Uninstall-RealSense
	}
	else {
		Write-Host "RealSense SDK version $rsVersion verified at $REALSENSE_DEST_FOLDER"
		$REALSENSE_NEEDS_INSTALL = $false
	}

	if ($REALSENSE_NEEDS_INSTALL) {
		Write-Section "Installing RealSense SDK ${REALSENSE_VERSION}"
		$REALSENSE_INSTALLER = "${DLSTREAMER_TMP}\RealSense.SDK-WIN10-${REALSENSE_VERSION_FULL}.exe"
		Write-Host "Downloading RealSense SDK installer..."
		Invoke-DownloadFile -OutFile $REALSENSE_INSTALLER -Uri "https://github.com/realsenseai/librealsense/releases/download/v${REALSENSE_VERSION}/RealSense.SDK-WIN10-${REALSENSE_VERSION_FULL}.exe"

		Write-Host "Installing RealSense SDK..."
		# /TYPE=full selects every component, including the developer files.
		$process = Start-Process -Wait -PassThru -FilePath $REALSENSE_INSTALLER -ArgumentList "/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART", "/SP-", "/TYPE=full", "/LOG=`"${DLSTREAMER_TMP}\realsense_sdk_install.log`""
		if ($process.ExitCode -ne 0) {
			Write-Error "RealSense SDK installation failed with exit code: $($process.ExitCode) - see ${DLSTREAMER_TMP}\realsense_sdk_install.log"
			exit 1
		}
		$REALSENSE_DEST_FOLDER = Get-RealSenseInstallDir
		Write-Section "Done"
	}
	else {
		Write-Section "RealSense SDK ${REALSENSE_VERSION} already installed"
	}

	if (-Not $REALSENSE_DEST_FOLDER -or -Not (Test-Path "$REALSENSE_DEST_FOLDER\include\librealsense2\rs.hpp")) {
		Write-Error "RealSense SDK headers not found under '$REALSENSE_DEST_FOLDER' after installation"
		exit 1
	}
}

# ============================================================================
# Git
# ============================================================================
$gitInstalled = $null -ne (Get-Command git -ErrorAction SilentlyContinue)
if (-Not $gitInstalled) {
	Write-Section "Installing Git"
	winget install --id Git.Git --source winget --silent --accept-package-agreements --accept-source-agreements
	Update-Path
	Write-Section "Done"
}
else {
	git --version
	Write-Section "Git already installed"
}

# ============================================================================
# Long paths
# ============================================================================
$longPathsKey = "HKLM:\SYSTEM\CurrentControlSet\Control\FileSystem"
$longPathsEnabled = (Get-ItemProperty -Path $longPathsKey -Name "LongPathsEnabled" -ErrorAction SilentlyContinue).LongPathsEnabled
if ($longPathsEnabled -ne 1) {
	Write-Section "Enabled Windows long paths"
	New-ItemProperty -Path $longPathsKey -Name "LongPathsEnabled" -Value 1 -PropertyType DWORD -Force | Out-Null
}
else {
	Write-Section "Windows long paths already enabled"
}
# Ensure Git also handles long paths
if ($null -ne (Get-Command git -ErrorAction SilentlyContinue)) {
	if ((git config --system --get core.longpaths) -ne "true") {
		git config --system core.longpaths true
	}
}

# ============================================================================
# CMake
# ============================================================================
# Prefer the winget-managed Kitware.CMake install over whatever cmake happens to
# be first on PATH.
function Get-WinGetCMakePath {
	# "winget list <id> --details" prints the install location, but only as a
	# "Installed Location: <path>" text line. Match on the value instead of the
	# label: any "<label>: <value>" line whose value is an absolute directory
	# holding bin\cmake.exe. Returns $null when the package is not installed.
	$details = winget list Kitware.CMake --details 2>$null
	if (-Not $details) {
		return $null
	}
	foreach ($line in $details) {
		if ($line -notmatch '^\s*[^:]+:\s*(\S.*?)\s*$') {
			continue
		}
		try {
			$value = $Matches[1]
			if (-Not [System.IO.Path]::IsPathRooted($value)) {
				continue
			}
			$candidate = Join-Path $value "bin\cmake.exe"
			if (Test-Path -LiteralPath $candidate) {
				return $candidate
			}
		}
		catch {
			# Not a usable path (illegal characters) - keep looking.
			continue
		}
	}
	return $null
}

$CMAKE_EXE = Get-WinGetCMakePath
if (-Not $CMAKE_EXE) {
	Write-Section "Installing CMake"
	winget install --id Kitware.CMake --source winget --silent --accept-package-agreements --accept-source-agreements
	Update-Path
	$CMAKE_EXE = Get-WinGetCMakePath
	Write-Section "Done"
}

if ($CMAKE_EXE) {
	Write-Host "Using CMake from winget install: $CMAKE_EXE"
}
else {
	# Fallback: whatever is on PATH. Everything downstream is given the resolved
	# path explicitly so the same binary is used throughout.
	$cmakeOnPath = Get-Command cmake -ErrorAction SilentlyContinue
	if (-Not $cmakeOnPath) {
		Write-Error "CMake not found - the winget install did not succeed and no cmake is on PATH"
		exit 1
	}
	$CMAKE_EXE = $cmakeOnPath.Source
	Write-Host "Warning: Kitware.CMake install not found; falling back to CMake on PATH: $CMAKE_EXE"
}
& $CMAKE_EXE --version
Write-Section "CMake ready"

# ============================================================================
# NSIS
# ============================================================================
$nsisInstalled = (winget list --id NSIS.NSIS --source winget 2>$null | Select-String "NSIS.NSIS").Count -gt 0
if (-Not $nsisInstalled) {
	Write-Section "Installing NSIS"
	winget install --id NSIS.NSIS --source winget --silent --accept-package-agreements --accept-source-agreements
	Update-Path
	Write-Section "Done"
}
else {
	Write-Section "NSIS already installed"
}

# Install NSIS plugins
$NSIS_PLUGINS = "${env:ProgramFiles(X86)}\NSIS\Plugins"
if (-Not (Test-Path "$NSIS_PLUGINS\x86-unicode\Crypto.dll")) {
	Invoke-DownloadFile -OutFile "${DLSTREAMER_TMP}\Crypto_plugin.zip" -Uri "https://nsis.sourceforge.io/mediawiki/images/c/cd/Crypto.zip"
	Expand-Archive -Path "${DLSTREAMER_TMP}\Crypto_plugin.zip" -DestinationPath "${DLSTREAMER_TMP}\Crypto_plugin" -Force
	Copy-Item -Path "${DLSTREAMER_TMP}\Crypto_plugin\Plugins\*" -Destination "$NSIS_PLUGINS" -Recurse -Force
}
if (-Not (Test-Path "$NSIS_PLUGINS\x86-unicode\EnVar.dll")) {
	Invoke-DownloadFile -OutFile "${DLSTREAMER_TMP}\EnVar_plugin.zip" -Uri "https://nsis.sourceforge.io/mediawiki/images/7/7f/EnVar_plugin.zip"
	Expand-Archive -Path "${DLSTREAMER_TMP}\EnVar_plugin.zip" -DestinationPath "${DLSTREAMER_TMP}\EnVar_plugin" -Force
	Copy-Item -Path "${DLSTREAMER_TMP}\EnVar_plugin\*" -Destination "${env:ProgramFiles(X86)}\NSIS" -Recurse -Force
}
if (-Not (Test-Path "$NSIS_PLUGINS\x86-unicode\w7tbp.dll")) {
	Invoke-DownloadFile -OutFile "${DLSTREAMER_TMP}\Win7TaskbarProgress_20091109.zip" -Uri "https://nsis.sourceforge.io/mediawiki/images/6/6f/Win7TaskbarProgress_20091109.zip"
	Expand-Archive -Path "${DLSTREAMER_TMP}\Win7TaskbarProgress_20091109.zip" -DestinationPath "${DLSTREAMER_TMP}\Win7TaskbarProgress" -Force
	Copy-Item -Path "${DLSTREAMER_TMP}\Win7TaskbarProgress\w7tbp.dll" -Destination "$NSIS_PLUGINS\x86-unicode" -Force
}
if (-Not (Test-Path "$NSIS_PLUGINS\x86-unicode\SysCompImg.dll")) {
	Invoke-DownloadFile -OutFile "${DLSTREAMER_TMP}\SysCompImg.zip" -Uri "https://nsis.sourceforge.io/mediawiki/images/b/be/SysCompImg.zip"
	Expand-Archive -Path "${DLSTREAMER_TMP}\SysCompImg.zip" -DestinationPath "${DLSTREAMER_TMP}\SysCompImg" -Force
	Copy-Item -Path "${DLSTREAMER_TMP}\SysCompImg\*" -Destination "$NSIS_PLUGINS" -Recurse -Force
}

# ============================================================================
# Upgrade with winget
# ============================================================================
winget upgrade Git.Git Kitware.CMake NSIS.NSIS -e --source winget

# ============================================================================
# Python
# ============================================================================
if (-Not (Test-PythonInstalled)) {
	Write-Section "Installing Python"
	Invoke-DownloadFile -OutFile "${DLSTREAMER_TMP}\python-${PYTHON_VERSION}-amd64.exe" -Uri "https://www.python.org/ftp/python/${PYTHON_VERSION}/python-${PYTHON_VERSION}-amd64.exe"
	$process = Start-Process -Wait -PassThru -FilePath "${DLSTREAMER_TMP}\python-${PYTHON_VERSION}-amd64.exe"  -ArgumentList "/quiet", "InstallAllUsers=1", "PrependPath=1", "Include_test=0"
	if ($process.ExitCode -ne 0) {
		Write-Error "Python installation failed with exit code: $($process.ExitCode)"
	}
	Update-Path
	Write-Section "Done"
}
else {
	python --version
	Write-Section "Python already installed"
}

# ============================================================================
# Final environment setup
# ============================================================================
Write-Section "Setting paths"
# Ensure GStreamer bin is in user PATH for GStreamer 1.28+
$GSTREAMER_BIN = "$GSTREAMER_DEST_FOLDER\bin"
$userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
if ($userPath -split ';' -notcontains $GSTREAMER_BIN) {
	[Environment]::SetEnvironmentVariable('Path', "$userPath;$GSTREAMER_BIN", [System.EnvironmentVariableTarget]::User)
	Write-Host "Added to user PATH: $GSTREAMER_BIN"
}

Update-Path
setx PKG_CONFIG_PATH "$GSTREAMER_DEST_FOLDER\lib\pkgconfig"
$env:PKG_CONFIG_PATH = "$GSTREAMER_DEST_FOLDER\lib\pkgconfig"
# Setup OpenVINO environment variables
. "$OPENVINO_DEST_FOLDER\setupvars.ps1"
# Setup VS environment variables
$env:MSBUILDDISABLENODEREUSE = 1
$env:UseMultiToolTask = "true"
$VSDEVSHELL = Join-Path $vsPath "Common7\Tools\Launch-VsDevShell.ps1"
& $VSDEVSHELL -Arch amd64
Write-Section "Done"

# ============================================================================
# gstanalytics patch (build + install)
# ============================================================================
Write-Section "Building gstanalytics zip"
& powershell -ExecutionPolicy Bypass -File $GSTANALYTICS_BUILD_SCRIPT `
	-GStreamerVersion $GSTREAMER_VERSION `
	-GStreamerDir     $GSTREAMER_DEST_FOLDER `
	-OutputZip        $GSTANALYTICS_ZIP `
	-CMakeExe         $CMAKE_EXE | Out-Host
# Stop here rather than carrying on
if ($LASTEXITCODE -ne 0) {
	Write-Error "gstanalytics build failed with exit code: $LASTEXITCODE"
	exit 1
}

& powershell -ExecutionPolicy Bypass -File $GSTANALYTICS_PATCH_SCRIPT `
	-Mode Check -GStreamerDir $GSTREAMER_DEST_FOLDER | Out-Host
if ($LASTEXITCODE -ne 0) {
	& powershell -ExecutionPolicy Bypass -File $GSTANALYTICS_PATCH_SCRIPT `
		-Mode Install -GStreamerDir $GSTREAMER_DEST_FOLDER | Out-Host
	if ($LASTEXITCODE -ne 0) {
		Write-Error "gstanalytics patch installation failed with exit code: $LASTEXITCODE"
		exit 1
	}
}
Write-Section "Done"

# ============================================================================
# Build DL Streamer
# ============================================================================
Write-Section "Preparing build directory"
$DLSTREAMER_BUILD = "${DLSTREAMER_SRC_LOCATION}\build"
if (Test-Path $DLSTREAMER_BUILD) {
	Remove-Item -LiteralPath $DLSTREAMER_BUILD -Recurse -Force -ErrorAction SilentlyContinue
	if (Test-Path $DLSTREAMER_BUILD) {
		# Second chance - rmdir copes with a few cases Remove-Item does not.
		& cmd /c rmdir /s /q "$DLSTREAMER_BUILD" 2>&1 | Out-Null
	}
	if (Test-Path $DLSTREAMER_BUILD) {
		Write-Error "Could not delete the build directory $DLSTREAMER_BUILD - close any Visual Studio instance holding build\.vs (or whatever else has files there open) and re-run"
		exit 1
	}
}
mkdir $DLSTREAMER_BUILD

Write-Section "Running CMake"
# Pass paths to CMake with forward slashes. CMake before 4.0 re-lexes the
# expansion of an unquoted argument, so a native Windows path can surface as an
# invalid escape sequence ("Invalid character escape '\U'" for C:\Users\...).
$VCPKG_CMAKE = (Join-Path $vsPath "VC\vcpkg\scripts\buildsystems\vcpkg.cmake").Replace('\', '/')
$buildArgs = @(
	"-DCMAKE_TOOLCHAIN_FILE=$VCPKG_CMAKE",
	"-S", $DLSTREAMER_SRC_LOCATION.Replace('\', '/'),
	"-B", $DLSTREAMER_BUILD.Replace('\', '/')
)
# RoboSense LiDAR backend: OFF by default, ON when -enableLidarRobosense is passed
# (CI does this for the installer). Passed explicitly either way so a reused build
# directory can't carry a stale cached value.
if ($enableLidarRobosense) {
	$buildArgs += "-DENABLE_LIDAR_ROBOSENSE=ON"
} else {
	$buildArgs += "-DENABLE_LIDAR_ROBOSENSE=OFF"
}
if ($enableTests) {
	$buildArgs += "-DENABLE_TESTS=ON"
} else {
	$buildArgs += "-DENABLE_TESTS=OFF"
}
# RealSense element: OFF unless -enableRealSense is passed (the SDK was installed above).
if ($enableRealSense) {
	$buildArgs += "-DENABLE_REALSENSE=ON"
	$buildArgs += "-DREALSENSE_SDK_DIR=$($REALSENSE_DEST_FOLDER.Replace('\', '/'))"
} else {
	$buildArgs += "-DENABLE_REALSENSE=OFF"
}
if ($buildInstaller -and $installerSkipCompression) {
	$buildArgs += "-DNSIS_SKIP_COMPRESSION=ON"
} else {
	$buildArgs += "-DNSIS_SKIP_COMPRESSION=OFF"
}
if ($buildInstaller -and $installerCodeSignScript) {
	if (-Not (Test-Path $installerCodeSignScript)) {
		Write-Error "Code sign script not found: $installerCodeSignScript"
		exit 1
	}
	$resolvedSignScript = (Resolve-Path $installerCodeSignScript).Path
	$buildArgs += "-DCODE_SIGN_SCRIPT=$($resolvedSignScript.Replace('\', '/'))"
	Write-Host "Code sign enabled: $resolvedSignScript"
} else {
	$buildArgs += "-DCODE_SIGN_SCRIPT="
}
& $CMAKE_EXE @buildArgs
if ($LASTEXITCODE -eq 0) {
	Write-Section "Building DL Streamer"
	& $CMAKE_EXE --build $DLSTREAMER_BUILD --parallel $env:NUMBER_OF_PROCESSORS --target ALL_BUILD --config Release
	if ($LASTEXITCODE -ne 0) {
		Write-Error "Build failed with exit code: $LASTEXITCODE"
		exit $LASTEXITCODE
	}

	if ($buildInstaller) {
		Write-Section "Packaging DL Streamer"
		& $CMAKE_EXE --build $DLSTREAMER_BUILD --target download_installer_deps --config Release
		if ($LASTEXITCODE -ne 0) {
			Write-Error "Downloading installer dependencies failed with exit code: $LASTEXITCODE"
			exit $LASTEXITCODE
		}
		& $CMAKE_EXE --build $DLSTREAMER_BUILD --target package_all --config Release
		if ($LASTEXITCODE -ne 0) {
			$nsisLog = "$DLSTREAMER_BUILD\_CPack_Packages\win64\NSIS\NSISOutput.log"
			if (Test-Path $nsisLog) {
				Write-Section "NSIS Output Log"
				Get-Content $nsisLog
			}
			Write-Error "Packaging failed with exit code: $LASTEXITCODE"
			exit $LASTEXITCODE
		}
	}
	Write-Section "Done"

	if ($setEnv) {
		Write-Section "Setting DL Streamer developer environment variables"
		$DLS_BIN = "$DLSTREAMER_BUILD\intel64\Release\bin"
		$OV_BIN = "$OPENVINO_DEST_FOLDER\runtime\bin\intel64\Release"
		$OV_TBB = "$OPENVINO_DEST_FOLDER\runtime\3rdparty\tbb\bin"

		$pathsToAdd = @($DLS_BIN, $OV_BIN, $OV_TBB)
		$userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
		$existingEntries = $userPath -split ';'
		foreach ($p in $pathsToAdd) {
			if ($existingEntries -notcontains $p) {
				$userPath = "$userPath;$p"
				Write-Host "Added to user PATH: $p"
			}
		}
		[Environment]::SetEnvironmentVariable('Path', $userPath, [System.EnvironmentVariableTarget]::User)

		[Environment]::SetEnvironmentVariable('GST_PLUGIN_PATH', $DLS_BIN, [System.EnvironmentVariableTarget]::User)
		Write-Host "Set GST_PLUGIN_PATH = $DLS_BIN"

		Write-Section "Done"
	}
}
else {
	Write-Section "!CMake error!"
	exit $LASTEXITCODE
}
