param(
    [switch]$Cold,        # ignore the saved state: cold boot (like pressing the reset button)
    [switch]$FastBoot,    # skip the slot signature check (breaks fidelity, see NOTES.md)
    [switch]$NoViewer,    # start Renode only (no window) and return; power off with disconnect-usb.ps1 -StopVM
    [switch]$RealFlashTiming,  # flash program/erase busy times at datasheet values (default: 10%, much faster DFU updates)
    [string]$StateDir = "",  # state folder (default emu\state); tests use a copy
    [int]$FrontendPort = 4444,
    [int]$MonitorPort = 4445,
    [int]$Scale = 2,
    [double]$AutoClose = 0,  # test aid: power off (save state) after N seconds
    [int]$UsbIpPort = 3240   # Renode USB/IP server exporting the calculator's USB device (Renode listens on all interfaces; a firewall rule blocks it from the network)
)
# Starts the emulated N0120 in Renode (headless) plus the live viewer window.
# "Power off" in the viewer saves the whole machine to emu\state\snapshot.save; the next
# start resumes from it (RAM kept, as in the real calculator's stop mode). -Cold ignores it.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$renodeDir = if ($env:RENODE_DIR) { $env:RENODE_DIR } else { Join-Path $root 'tools\renode\renode_1.17.1-portable' }
$renode = Join-Path $renodeDir 'renode.exe'
if (-not (Test-Path $renode)) {
    throw "Renode not found at $renode (set RENODE_DIR to override)"
}
$python = Join-Path $root '.venv\Scripts\python.exe'
$logs = Join-Path $PSScriptRoot 'logs'
if (-not $StateDir) { $StateDir = Join-Path $PSScriptRoot 'state' }
$StateDir = [IO.Path]::GetFullPath($StateDir)
$snapshot = Join-Path $StateDir 'snapshot.save'
New-Item -ItemType Directory -Force $logs, $StateDir | Out-Null
& (Join-Path $PSScriptRoot 'build_peripherals.ps1') | Out-Null

# A snapshot only loads with the exact model assembly it was saved with (any change to the
# C# models' fields makes Renode reject it as "incompatible"). The DLL hash is recorded next
# to the snapshot; on a mismatch the snapshot is set aside and the machine cold-boots.
$dll = Join-Path $PSScriptRoot 'peripherals\bin\N0120Peripherals.dll'
$dllHash = (Get-FileHash $dll -Algorithm SHA256).Hash
$hashFile = "$snapshot.dll-sha256"
if (-not $Cold -and (Test-Path $snapshot)) {
    $saved = if (Test-Path $hashFile) { (Get-Content $hashFile -Raw).Trim() } else { '' }
    if ($saved -ne $dllHash) {
        $aside = Join-Path $StateDir ("snapshot.incompatible-{0:yyyyMMdd-HHmmss}.save" -f (Get-Date))
        Move-Item $snapshot $aside
        if (Test-Path $hashFile) { Remove-Item $hashFile }
        Write-Warning "The saved state was made with other emulator models and can't be resumed; moved to $aside. Cold boot (RAM content is lost, flash is kept)."
    }
}
if (-not (Test-Path (Join-Path $StateDir 'extflash.bin')) -or -not (Test-Path (Join-Path $StateDir 'intflash.bin'))) {
    throw "No calculator state in $StateDir. Create one from a firmware file: ..\.venv\Scripts\python.exe make_state.py <firmware.dfu> `"$StateDir`""
}
$startTime = Get-Date

$r = $root -replace '\\', '/'
$s = $StateDir -replace '\\', '/'
$lines = @("`$root?=@$r", "`$state?=@$s", "logFile @$r/emu/logs/session.log true")
if (-not $Cold -and (Test-Path $snapshot)) {
    Write-Host "Resuming from $snapshot"
    $lines += "Load @$($snapshot -replace '\\', '/')"
    $lines += 'mach set "n0120"'
} else {
    Write-Host "Cold boot"
    $lines += "include @$r/emu/boot.resc"
    if ($FastBoot) { $lines += "include @$r/emu/fastboot.resc" }
}
$flashTiming = if ($RealFlashTiming) { '100' } else { '10' }
$lines += "octospi1 BusyTimePercent $flashTiming"          # also applied after a resume (the snapshot keeps the old value)
$lines += "flashController BusyTimePercent $flashTiming"
$lines += "emulation CreateUSBIPServer $UsbIpPort `"usb`""
$lines += 'host.usb Register sysbus.usb1'
$lines += "lcd StartFrontendServer $FrontendPort"
$lines += 'start'
$script = Join-Path $logs 'start_generated.resc'
[IO.File]::WriteAllText($script, ($lines -join "`n") + "`n", [Text.UTF8Encoding]::new($false))

$proc = Start-Process -FilePath $renode -ArgumentList @('--disable-gui', '--port', "$MonitorPort", "`"$script`"") `
    -WindowStyle Hidden -PassThru -RedirectStandardOutput (Join-Path $logs 'renode_stdout.txt') -RedirectStandardError (Join-Path $logs 'renode_stderr.txt')
if ($proc.HasExited) {
    throw "Renode exited immediately with code $($proc.ExitCode). See $logs\renode_stdout.txt and $logs\renode_stderr.txt"
}
if ($NoViewer) {
    Write-Host "Renode started without the viewer (PID $($proc.Id), monitor port $MonitorPort)."
    return
}
try {
    & $python (Join-Path $PSScriptRoot 'viewer.py') --frontend $FrontendPort --monitor $MonitorPort --snapshot $snapshot --scale $Scale --autoclose $AutoClose
} finally {
    if (-not $proc.WaitForExit(15000)) { Stop-Process -Id $proc.Id -Force }
    if ((Test-Path $snapshot) -and (Get-Item $snapshot).LastWriteTime -gt $startTime) {
        Set-Content -Path $hashFile -Value $dllHash -Encoding ascii
    }
}
