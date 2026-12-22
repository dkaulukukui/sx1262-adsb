<#
.SYNOPSIS
Run host/avr_bridge.py hidden at every Windows log-on, for unattended tests.

.DESCRIPTION
Registers a Task Scheduler task for the current user (no administrator
rights needed) that starts the bridge with pythonw at log-on:

  avr_bridge.py auto --quiet --log RUN --record RUN --logfile RUN\bridge.log

RUN is misc\runs\<Run> in this repository unless -Folder is given. The
bridge serves AVR on 127.0.0.1:30002 as usual, writes every message with its
arrival time to RUN\messages-YYYYMMDD.tsv, the board's counters to
RUN\status.log, and strong captures to RUN\trace-*.txt. "auto" follows the
board to whatever COM port it gets. Report on a run with:

  py host\summarize.py misc\runs\<Run> --ref LAT,LON

Run it again with another -Run name to start a new folder for the next test.

.EXAMPLE
powershell -ExecutionPolicy Bypass -File host\install_bridge_task.ps1 -Run baseline -Start

.EXAMPLE
powershell -ExecutionPolicy Bypass -File host\install_bridge_task.ps1 -Remove
#>
param(
    [string]$Run = "baseline",   # Folder name under misc\runs.
    [string]$Folder,             # Or an explicit folder for the run.
    [string]$Port = "auto",      # A COM port, or auto.
    [switch]$Start,              # Stop any running bridge and start the task now.
    [switch]$Remove              # Stop the bridge and delete the task.
)
$ErrorActionPreference = "Stop"
$TaskName = "SX1262 AVR bridge"

function Stop-Bridges {
    Get-CimInstance Win32_Process -Filter "Name like 'py%.exe'" |
        Where-Object { $_.CommandLine -match 'avr_bridge\.py' } |
        ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue
                         "stopped bridge process $($_.ProcessId)" }
}

if ($Remove) {
    Stop-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
    Unregister-ScheduledTask -TaskName $TaskName -Confirm:$false -ErrorAction SilentlyContinue
    Stop-Bridges
    "removed task '$TaskName'"
    return
}

$repo = Split-Path -Parent $PSScriptRoot
$bridge = Join-Path $PSScriptRoot "avr_bridge.py"
if (-not $Folder) { $Folder = Join-Path $repo "misc\runs\$Run" }
New-Item -ItemType Directory -Force -Path $Folder | Out-Null
$pyw = (Get-Command pyw.exe).Source   # The py launcher's no-console twin.

$arguments = "-3 `"$bridge`" $Port --quiet --log `"$Folder`" --record `"$Folder`" " +
             "--logfile `"$Folder\bridge.log`""
$user = "$env:USERDOMAIN\$env:USERNAME"
$action = New-ScheduledTaskAction -Execute $pyw -Argument $arguments -WorkingDirectory $repo
$trigger = New-ScheduledTaskTrigger -AtLogOn -User $user
# No time limit, keep going on battery, and start again if it ever exits.
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
    -ExecutionTimeLimit ([TimeSpan]::Zero) -RestartCount 999 `
    -RestartInterval (New-TimeSpan -Minutes 1) -MultipleInstances IgnoreNew -StartWhenAvailable
$principal = New-ScheduledTaskPrincipal -UserId $user -LogonType Interactive -RunLevel Limited
Register-ScheduledTask -TaskName $TaskName -Action $action -Trigger $trigger -Settings $settings `
    -Principal $principal -Force `
    -Description "Serve the SX1262 receiver's AVR stream and record the run in $Folder" | Out-Null
"registered task '$TaskName': $pyw $arguments"

if ($Start) {
    Stop-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
    Stop-Bridges
    Start-Sleep -Seconds 1
    Start-ScheduledTask -TaskName $TaskName
    "started; log in $Folder\bridge.log"
}
