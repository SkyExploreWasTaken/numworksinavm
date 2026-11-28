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
param([string]$StateDir = "", [int]$MonitorPort = 4445)
$ErrorActionPreference = 'Stop'
$emu = $PSScriptRoot
$root = Split-Path -Parent $emu
$logs = Join-Path $emu 'logs'
New-Item -ItemType Directory -Force $logs | Out-Null
$log = Join-Path $logs ("reinstall-samever-{0:yyyyMMdd-HHmmss}.log" -f (Get-Date))
Start-Transcript -Path $log | Out-Null
$dfu = Join-Path $root 'tools\dfu-util\dfu-util-0.11-binaries\win64\dfu-util.exe'
$fw = Join-Path $root 'firmware\extracted'
$result = 'FAIL'
function Say([string]$m, [string]$c = 'Gray') { Write-Host $m -ForegroundColor $c }

function Get-NumWorksDevices {
    $vhci = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -like 'USBip*Host Controller*' } | ForEach-Object { $_.InstanceId })
    foreach ($d in @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -match 'VID_0483&PID_(A291|DF11)' })) {
        $id = $d.InstanceId; $virtual = $false
        for ($i = 0; $i -lt 6 -and $id; $i++) {
            if ($vhci -contains $id) { $virtual = $true; break }
            try { $id = (Get-PnpDeviceProperty -InstanceId $id -KeyName 'DEVPKEY_Device_Parent' -ErrorAction Stop).Data } catch { break }
        }
        [pscustomobject]@{ InstanceId = $d.InstanceId; Status = $d.Status; Virtual = $virtual }
    }
}

function Get-Alt0 {
    $o = & $dfu -l 2>&1 | Out-String
    $m = [regex]::Match($o, 'alt=0, name="([^"]*)"')
    if ($m.Success) { return $m.Groups[1].Value } else { return $null }
}

try {
    $devs = @(Get-NumWorksDevices)
    if ($devs | Where-Object { -not $_.Virtual }) {
        throw "A real NumWorks calculator is plugged in ($(($devs | Where-Object { -not $_.Virtual })[0].InstanceId)). Unplug it first: this script must only reach the VM."
    }
    if (-not ($devs | Where-Object { $_.Virtual -and $_.Status -eq 'OK' })) {
        Say '== The VM is not attached: running connect-usb.ps1 first' Cyan
        $a = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $emu 'connect-usb.ps1'))
        if ($StateDir) { $a += @('-StateDir', $StateDir) }
        & (Get-Process -Id $PID).Path @a
        if ($LASTEXITCODE -ne 0) { throw 'connect-usb.ps1 failed' }
    }
    $alt0 = Get-Alt0
    if (-not $alt0) { throw 'dfu-util does not see the calculator' }
    Say "Current flash layout: $alt0"
    if ($alt0 -like '@Flash/0x90030000/*') {
        $slot = 'B'; $addr = '0x90400000'; $image = Join-Path $fw '0x90400000.bin'; $blank = '0x907F0000'; $blankFile = Join-Path $fw '0x907F0000.bin'
    } elseif ($alt0 -like '@Flash/0x90000000/*0x90430000*') {
        $slot = 'A'; $addr = '0x90000000'; $image = Join-Path $fw '0x90000000.bin'; $blank = '0x903F0000'; $blankFile = Join-Path $fw '0x903F0000.bin'
    } else { throw "Unknown flash layout '$alt0' (recovery mode?)" }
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
    $running = if ($back -like '@Flash/0x90030000/*') { 'A' } else { 'B' }
    Say ("Back after {0:N1} s, running slot {1} ({2})" -f $sw.Elapsed.TotalSeconds, $running, $back) Green
    if ($running -ne $slot) { Say "(Equal versions: the bootloader keeps slot A. Slot $slot now holds the reinstalled $ver.)" Yellow }
    $result = 'PASS'
} catch {
    Say "FAIL - $($_.Exception.Message)" Red
}
Say "$result - log: $log"
Stop-Transcript | Out-Null
if ($result -ne 'PASS') { exit 1 }
