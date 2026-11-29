<#
Reinstalls the SAME firmware version (Epsilon 26.4.0, from firmware.dfu) on the emulated
calculator, the way an update does: erase + write the slot that is not running, write the
.dfu's blank 64 KB block for that slot, then "leave" (the calculator resets and reboots).
The NumWorks website always installs the latest version, so it cannot do this.

  .\reinstall-samever.ps1 [-StateDir <folder>]   (connects the VM first if needed)
Only ever talks to the VM: it refuses to run if a real NumWorks calculator is plugged in.

Facts this relies on (checked 2026-11-28, see NOTES.md):
- running slot A: the DFU flash string is "@Flash/0x90030000/..."  -> write slot B (0x90400000)
- running slot B: "@Flash/0x90000000/.../0x90430000/..."            -> write slot A (0x90000000)
- the bootloader boots the slot with the higher version; with EQUAL versions it boots slot A.
  So after a same-version reinstall into B the calculator keeps running A (as a real one would).
#>
param(
    [string]$StateDir = "",
    [int]$MonitorPort = 4445,
    [int]$UsbIpPort = 3240
)
$ErrorActionPreference = 'Stop'
$emu = $PSScriptRoot
$root = Split-Path -Parent $emu
$logs = Join-Path $emu 'logs'
New-Item -ItemType Directory -Force $logs | Out-Null
$log = Join-Path $logs ("reinstall-samever-{0:yyyyMMdd-HHmmss}.log" -f (Get-Date))
Start-Transcript -Path $log | Out-Null

. (Join-Path $emu 'usb-common.ps1')
$tools = Resolve-N0120Tools $root
$dfu = $tools.DfuUtil
$usbip = $tools.Usbip
$py = $tools.Python
$fw = Join-Path $root 'firmware\extracted'
$result = 'FAIL'
function Say([string]$m, [string]$c = 'Gray') { Write-Host $m -ForegroundColor $c }

function Get-NumWorksDevices {
    $vhci = Get-UsbIpVhciIds
    foreach ($d in @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -match 'VID_0483&PID_(A291|DF11)' })) {
        [pscustomobject]@{
            InstanceId = $d.InstanceId
            Status     = $d.Status
            Virtual    = (Test-IsVirtualUsbIp $d.InstanceId $vhci)
        }
    }
}

function Get-Alt0 {
    $o = & $dfu -l 2>&1 | Out-String
    $m = [regex]::Match($o, 'alt=0, name="([^"]*)"')
    if ($m.Success) { return $m.Groups[1].Value } else { return $null }
}

function Ensure-WatcherRunning {
    $pidFile = Join-Path $logs 'usb_reattach_watcher.pid'
    $alive = $null
    if (Test-Path $pidFile) {
        $oldRaw = (Get-Content $pidFile -ErrorAction SilentlyContinue | Select-Object -First 1)
        $oldPid = 0
        if ($oldRaw -and [int]::TryParse($oldRaw.Trim(), [ref]$oldPid) -and $oldPid -gt 0) {
            $proc = Get-Process -Id $oldPid -ErrorAction SilentlyContinue
            if ($proc -and $proc.ProcessName -like 'python*') { $alive = $proc }
        }
    }
    if (-not $alive) {
        if (-not (Test-Path $py)) { throw "Python not found at $py" }
        Remove-Item $pidFile -ErrorAction SilentlyContinue
        $watcherLog = Join-Path $logs 'usb_reattach_watcher.log'
        $null = Start-Process -FilePath $py -ArgumentList @(
            (Join-Path $emu 'usb_reattach_watcher.py'),
            '--port', "$UsbIpPort",
            '--monitor', "$MonitorPort",
            '--usbip', $usbip,
            '--log', $watcherLog,
            '--pidfile', $pidFile
        ) -WindowStyle Hidden -PassThru
        for ($i = 0; $i -lt 40 -and -not (Test-Path $pidFile); $i++) { Start-Sleep -Milliseconds 250 }
        $newPidRaw = if (Test-Path $pidFile) { (Get-Content $pidFile -ErrorAction SilentlyContinue | Select-Object -First 1) } else { $null }
        $newPid = 0
        $watcherProc = if ($newPidRaw -and [int]::TryParse($newPidRaw.Trim(), [ref]$newPid)) { Get-Process -Id $newPid -ErrorAction SilentlyContinue } else { $null }
        if (-not $watcherProc -or $watcherProc.ProcessName -notlike 'python*') {
            throw "re-attach watcher failed to start (see $watcherLog)"
        }
        Say "Started re-attach watcher (PID $newPid)" Gray
    }
}

try {
    if (-not (Test-Path $dfu)) { throw "dfu-util not found at $dfu" }
    Assert-NoRealCalculator
    $devs = @(Get-NumWorksDevices)
    if (-not ($devs | Where-Object { $_.Virtual -and $_.Status -eq 'OK' })) {
        Say '== The VM is not attached: running connect-usb.ps1 first' Cyan
        $a = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $emu 'connect-usb.ps1'),
               '-MonitorPort', "$MonitorPort", '-UsbIpPort', "$UsbIpPort")
        if ($StateDir) { $a += @('-StateDir', $StateDir) }
        & (Get-Process -Id $PID).Path @a
        if ($LASTEXITCODE -ne 0) { throw 'connect-usb.ps1 failed' }
    } else {
        Ensure-WatcherRunning
    }
    $alt0 = Get-Alt0
    if (-not $alt0) { throw 'dfu-util does not see the calculator' }
    Say "Current flash layout: $alt0"
    if ($alt0 -like '@Flash/0x90030000/*') {
        $slot = 'B'; $addr = '0x90400000'; $image = Join-Path $fw '0x90400000.bin'; $blank = '0x907F0000'; $blankFile = Join-Path $fw '0x907F0000.bin'
    } elseif ($alt0 -like '@Flash/0x90000000/*0x90430000*') {
        $slot = 'A'; $addr = '0x90000000'; $image = Join-Path $fw '0x90000000.bin'; $blank = '0x903F0000'; $blankFile = Join-Path $fw '0x903F0000.bin'
    } else { throw "Unknown flash layout '$alt0' (recovery mode?)" }
    if (-not (Test-Path $image)) { throw "Extracted slot image missing: $image (run dfuse_parse.py)" }
    if (-not (Test-Path $blankFile)) { throw "Extracted blank block missing: $blankFile (run dfuse_parse.py)" }
    $hdr = [IO.File]::ReadAllBytes($image)[12..17]
    $ver = [Text.Encoding]::ASCII.GetString($hdr).TrimEnd([char]0)
    Say "Running slot is the other one: writing Epsilon $ver to slot $slot ($addr), then leave" Cyan
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $o = & $dfu -d 0483:a291 -a 0 -s $blank -D $blankFile 2>&1 | Out-String
    if ($LASTEXITCODE -ne 0) { throw "writing the blank block at $blank failed:`n$o" }
    $o = & $dfu -d 0483:a291 -a 0 -s "$($addr):leave" -D $image 2>&1 | Out-String
    if ($LASTEXITCODE -ne 0) { throw "writing slot $slot failed:`n$o" }
    Say ("Written in {0:N1} s; the calculator resets now" -f $sw.Elapsed.TotalSeconds) Green
    $deadline = (Get-Date).AddSeconds(60); $back = $null
    Start-Sleep -Seconds 1
    while (-not $back -and (Get-Date) -lt $deadline) {
        $back = Get-Alt0
        if (-not $back) { Start-Sleep -Milliseconds 500 }
    }
    if (-not $back) { throw 'the calculator did not come back within 60 s (is the re-attach watcher running? connect-usb.ps1 starts it)' }
    if ($back -like '@Flash/0x90030000/*') { $running = 'A' }
    elseif ($back -like '@Flash/0x90000000/*0x90430000*') { $running = 'B' }
    else { throw "Unexpected post-reboot flash layout '$back'" }
    Say ("Back after {0:N1} s, running slot {1} ({2})" -f $sw.Elapsed.TotalSeconds, $running, $back) Green
    if ($running -ne $slot) { Say "(Equal versions: the bootloader keeps slot A. Slot $slot now holds the reinstalled $ver.)" Yellow }
    $result = 'PASS'
} catch {
    Say "FAIL - $($_.Exception.Message)" Red
}
Say "$result - log: $log"
Stop-Transcript | Out-Null
if ($result -ne 'PASS') { exit 1 }
