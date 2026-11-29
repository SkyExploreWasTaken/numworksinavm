<#
Detaches the emulated NumWorks from Windows (usbip detach) and optionally powers the VM off.

  .\disconnect-usb.ps1           detach only (unplugs virtual cable unless -KeepCable; VM keeps running)
  .\disconnect-usb.ps1 -StopVM   detach, then power off: save the state (snapshot) and quit Renode
  disconnect-usb.cmd             double-click version (detach only)
#>
param(
    [switch]$StopVM,
    [switch]$KeepCable,
    [string]$StateDir = "",
    [int]$MonitorPort = 4445,
    [int]$UsbIpPort = 3240
)
$ErrorActionPreference = 'Stop'
$emu = $PSScriptRoot
$root = Split-Path -Parent $emu
$logs = Join-Path $emu 'logs'
New-Item -ItemType Directory -Force $logs | Out-Null
$log = Join-Path $logs ("disconnect-usb-{0:yyyyMMdd-HHmmss}.log" -f (Get-Date))
Start-Transcript -Path $log | Out-Null

. (Join-Path $emu 'usb-common.ps1')
$tools = Resolve-N0120Tools $root
$usbip = $tools.Usbip
if (-not $StateDir) { $StateDir = Join-Path $emu 'state' }
$snapshot = Join-Path ([IO.Path]::GetFullPath($StateDir)) 'snapshot.save'

$ok = $true
# Stop the re-attach watcher started by connect-usb.ps1 first (otherwise it re-attaches).
$pidFile = Join-Path $logs 'usb_reattach_watcher.pid'
if (Stop-UsbWatcher $pidFile $usbip) {
    Write-Host "Stopped the re-attach watcher." -ForegroundColor Green
}

if (Test-Path $usbip) {
    $ports = @(Get-UsbIpAttachedPorts $usbip $UsbIpPort '1-0')
    if ($ports.Count -eq 0) {
        Write-Host "No USB/IP device attached for 127.0.0.1:$UsbIpPort/1-0." -ForegroundColor Gray
    }
    foreach ($n in $ports) {
        $r = Invoke-ExternalTool $usbip @('detach', '-p', "$n") 20
        if ($r.Code -eq 0 -or $r.Out -match 'success') {
            Write-Host "Detached port $n." -ForegroundColor Green
        } else {
            Write-Host "Detach of port $n failed: $($r.Out)" -ForegroundColor Red
            $ok = $false
        }
    }
} else {
    Write-Host "usbip-win2 not installed ($usbip missing)." -ForegroundColor Yellow
}

if (-not $StopVM -and -not $KeepCable -and (Test-TcpPort $MonitorPort)) {
    try {
        [void](Invoke-Monitor 'board UnplugUsb' $MonitorPort 4000)
        Write-Host 'Unplugged virtual USB cable.' -ForegroundColor Gray
    } catch {
        Write-Host "Could not unplug virtual USB cable via monitor: $($_.Exception.Message)" -ForegroundColor Yellow
    }
}

if ($StopVM) {
    if (Test-TcpPort $MonitorPort) {
        $before = if (Test-Path $snapshot) { (Get-Item $snapshot).LastWriteTime } else { [DateTime]::MinValue }
        Write-Host 'Powering the VM off (saving its state)...' -ForegroundColor Cyan
        [void](Invoke-Monitor 'pause' $MonitorPort 4000)
        [void](Invoke-Monitor 'host RemoveHostMachineElement "usb"' $MonitorPort 4000)
        [void](Invoke-Monitor ("Save @" + ($snapshot -replace '\\', '/')) $MonitorPort 30000)
        [void](Invoke-Monitor 'quit' $MonitorPort 4000)
        if ((Test-Path $snapshot) -and (Get-Item $snapshot).LastWriteTime -gt $before) {
            # Same bookkeeping as start.ps1: the snapshot is tied to this model DLL.
            $dll = Join-Path $emu 'peripherals\bin\N0120Peripherals.dll'
            Set-Content -Path "$snapshot.dll-sha256" -Value (Get-FileHash $dll -Algorithm SHA256).Hash -Encoding ascii
            Write-Host "State saved to $snapshot; Renode stopped." -ForegroundColor Green
        } else {
            Write-Host 'Renode stopped, but the state was not saved (snapshot not updated).' -ForegroundColor Yellow
            $ok = $false
        }
    } else {
        Write-Host 'The VM is not running.' -ForegroundColor Gray
    }
}
Stop-Transcript | Out-Null
if (-not $ok) { exit 1 }
