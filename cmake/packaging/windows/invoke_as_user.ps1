# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================

# Runs a PowerShell script as the user logged on to the current session, with a
# limited (non-elevated) token, waits for it, prints its output and returns its
# exit code. Arguments after -Script are passed to the script. Used by the
# elevated installer so that per-user setup runs as the user who will use
# DL Streamer (not as the account that approved elevation) and without
# administrator rights.

# No [Parameter()] attributes: unknown arguments such as -Persist must land in $args.
param(
	[string]$Script,
	[int]$TimeoutMinutes = 30
)

$ErrorActionPreference = 'Stop'
if (-not $Script) {
	Write-Host 'Usage: invoke_as_user.ps1 -Script <path> [script arguments]'
	exit 1
}
$scriptArgs = @($args)

# SCHED_S_TASK_RUNNING, SCHED_S_TASK_HAS_NOT_RUN
$TASK_RUNNING = 0x41301
$TASK_HAS_NOT_RUN = 0x41303

# The interactive user is the owner of the shell (explorer.exe) in this session.
$sessionId = (Get-Process -Id $PID).SessionId
$shell = Get-CimInstance Win32_Process -Filter "Name='explorer.exe' AND SessionId=$sessionId" |
	Select-Object -First 1
if (-not $shell) {
	Write-Host "Error: no interactive user is logged on to session $sessionId."
	Write-Host "Run '$Script $($scriptArgs -join ' ')' as the user who will use DL Streamer."
	exit 1
}
$sid = (Invoke-CimMethod -InputObject $shell -MethodName GetOwnerSid).Sid
$user = (New-Object System.Security.Principal.SecurityIdentifier $sid).Translate(
	[System.Security.Principal.NTAccount]).Value
Write-Host "Running $(Split-Path -Leaf $Script) as $user (non-elevated)"

# Output file, created here (admin-only location) and made writable by the user.
$log = Join-Path $PSScriptRoot ("invoke_as_user_{0}.log" -f [guid]::NewGuid().ToString('N'))
New-Item -ItemType File -Path $log -Force | Out-Null
& icacls.exe $log /grant "*${sid}:(M)" | Out-Null

function Quote([string]$s) { "'" + $s.Replace("'", "''") + "'" }
$command = "& $(Quote $Script) $($scriptArgs -join ' ') *> $(Quote $log); exit `$LASTEXITCODE"
$encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($command))

$taskName = "DLStreamerSetup-$([guid]::NewGuid().ToString('N'))"
$action = New-ScheduledTaskAction -Execute "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe" `
	-Argument "-NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -EncodedCommand $encoded"
$principal = New-ScheduledTaskPrincipal -UserId $user -LogonType Interactive -RunLevel Limited
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
	-ExecutionTimeLimit (New-TimeSpan -Minutes $TimeoutMinutes)

$exitCode = 1
try {
	Register-ScheduledTask -TaskName $taskName -Action $action -Principal $principal -Settings $settings | Out-Null
	Start-ScheduledTask -TaskName $taskName

	$deadline = (Get-Date).AddMinutes($TimeoutMinutes)
	while ($true) {
		Start-Sleep -Seconds 1
		$task = Get-ScheduledTask -TaskName $taskName
		$result = (Get-ScheduledTaskInfo -TaskName $taskName).LastTaskResult
		if ($task.State -ne 'Running' -and $task.State -ne 'Queued' -and
			$result -ne $TASK_RUNNING -and $result -ne $TASK_HAS_NOT_RUN) {
			$exitCode = $result
			break
		}
		if ((Get-Date) -gt $deadline) {
			Write-Host "Error: $(Split-Path -Leaf $Script) did not finish within $TimeoutMinutes minutes."
			Stop-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
			break
		}
	}
}
catch {
	Write-Host "Error: failed to run $(Split-Path -Leaf $Script) as ${user}: $_"
}
finally {
	Unregister-ScheduledTask -TaskName $taskName -Confirm:$false -ErrorAction SilentlyContinue
	if (Test-Path $log) {
		Get-Content -Path $log | ForEach-Object { Write-Host $_ }
		Remove-Item -Path $log -Force -ErrorAction SilentlyContinue
	}
}
exit $exitCode
