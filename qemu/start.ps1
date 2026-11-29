# Launches the QEMU-emulated NumWorks N0120 calculator.
param(
    [switch]$NativeSdl,
    [switch]$NoViewer,
    [switch]$RealFlashTiming,
    [switch]$UsbPlugged,
    [int]$Scale = 2,
    [int]$FrontendPort = 4444,
    [int]$UsbIpPort = 3240,
    [int]$MonitorPort = 4445,
    [string]$StateDir = "",
    [double]$AutoClose = 0
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$qemuExe = Join-Path $PSScriptRoot 'bin\qemu-system-arm.exe'
if (-not (Test-Path $qemuExe)) { throw "QEMU binary not found at $qemuExe. Run qemu\build.ps1 first." }

$statePath = if ($StateDir) { [IO.Path]::GetFullPath($StateDir) } else { Join-Path $root 'emu\state' }
$stateForward = $statePath -replace '\\', '/'
$flashPct = if ($RealFlashTiming) { 100 } else { 10 }
$machOpts = "n0120,state-dir=$stateForward,frontend-port=$FrontendPort,usbip-port=$UsbIpPort,flash-time-pct=$flashPct"
if ($UsbPlugged) { $machOpts += ",usb=on" }

$display = if ($NativeSdl) { 'sdl' } else { 'none' }
$qemuArgs = @('-M', $machOpts, '-display', $display, '-monitor', "tcp:127.0.0.1:$MonitorPort,server=on,wait=off")

if ($NoViewer -or $NativeSdl) {
    $logs = Join-Path $PSScriptRoot 'logs'
    New-Item -ItemType Directory -Force $logs | Out-Null
    $p = Start-Process -FilePath $qemuExe -ArgumentList $qemuArgs -PassThru `
        -RedirectStandardOutput (Join-Path $logs 'qemu_stdout.txt') `
        -RedirectStandardError (Join-Path $logs 'qemu_stderr.txt')
    if ($p.HasExited) { throw "QEMU exited immediately ($($p.ExitCode))" }
    Write-Host "QEMU N0120 started (PID $($p.Id), frontend=$FrontendPort, monitor=$MonitorPort, usbip=$UsbIpPort, display=$display)"
    return
}

$py = Join-Path $root '.venv\Scripts\python.exe'
if (-not (Test-Path $py)) { throw "Python venv not found at $py" }
$logs = Join-Path $PSScriptRoot 'logs'
New-Item -ItemType Directory -Force $logs | Out-Null
$proc = Start-Process -FilePath $qemuExe -ArgumentList $qemuArgs -PassThru -WindowStyle Hidden `
    -RedirectStandardOutput (Join-Path $logs 'qemu_stdout.txt') `
    -RedirectStandardError (Join-Path $logs 'qemu_stderr.txt')
Start-Sleep -Milliseconds 300
if ($proc.HasExited) { throw "QEMU exited immediately ($($proc.ExitCode))" }

try {
    & $py (Join-Path $root 'emu\viewer.py') --qemu --frontend $FrontendPort --monitor $MonitorPort --scale $Scale --autoclose $AutoClose
} finally {
    if (-not $proc.HasExited) {
        Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
    }
}
