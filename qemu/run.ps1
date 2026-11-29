# Runs the QEMU-emulated N0120 headlessly for N wall-clock seconds, logging stdout/stderr.
param(
    [double]$Seconds = 5,
    [switch]$RealFlashTiming,
    [string]$StateDir = ""
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$qemuExe = Join-Path $PSScriptRoot 'bin\qemu-system-arm.exe'
if (-not (Test-Path $qemuExe)) { throw "QEMU binary not found at $qemuExe. Run qemu\build.ps1 first." }

$statePath = if ($StateDir) { [IO.Path]::GetFullPath($StateDir) } else { Join-Path $root 'emu\state' }
$stateForward = $statePath -replace '\\', '/'
$flashPct = if ($RealFlashTiming) { 100 } else { 10 }
$logs = Join-Path $PSScriptRoot 'logs'
New-Item -ItemType Directory -Force $logs | Out-Null

$p = Start-Process -FilePath $qemuExe -ArgumentList @(
    '-M', "n0120,state-dir=$stateForward,frontend-port=4494,usbip-port=3294,flash-time-pct=$flashPct",
    '-display', 'none'
) -PassThru -WindowStyle Hidden `
    -RedirectStandardOutput (Join-Path $logs 'run_stdout.txt') `
    -RedirectStandardError (Join-Path $logs 'run_stderr.txt')
try {
    Start-Sleep -Milliseconds ([int]($Seconds * 1000))
} finally {
    if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue }
}
