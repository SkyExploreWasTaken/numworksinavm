<#
Detaches the emulated NumWorks from Windows (usbip detach) and optionally powers the VM off.

  .\disconnect-usb.ps1           detach only (the VM keeps running)
  .\disconnect-usb.ps1 -StopVM   detach, then power off: save the state (snapshot) and quit Renode
  disconnect-usb.cmd             double-click version (detach only)
#>
param(
    [switch]$StopVM,
    [string]$StateDir = "",
    [int]$MonitorPort = 4445
)
$ErrorActionPreference = 'Stop'
$emu = $PSScriptRoot
$logs = Join-Path $emu 'logs'
New-Item -ItemType Directory -Force $logs | Out-Null
$log = Join-Path $logs ("disconnect-usb-{0:yyyyMMdd-HHmmss}.log" -f (Get-Date))
Start-Transcript -Path $log | Out-Null
$usbip = 'C:\Program Files\USBip\usbip.exe'
if (-not $StateDir) { $StateDir = Join-Path $emu 'state' }
$snapshot = Join-Path ([IO.Path]::GetFullPath($StateDir)) 'snapshot.save'

function Invoke-Monitor([string]$command, [int]$waitMs = 1500) {
    # The monitor serves one client at a time (the viewer may hold it briefly): retry.
    $client = $null
    for ($i = 0; $i -lt 20; $i++) {
        $client = New-Object System.Net.Sockets.TcpClient
        try { $client.Connect('127.0.0.1', $MonitorPort); break }
        catch { $client.Close(); $client = $null; if ($i -eq 19) { throw }; Start-Sleep -Milliseconds 500 }
    }
    try {
        $stream = $client.GetStream()
        Start-Sleep -Milliseconds 300
        $bytes = [Text.Encoding]::ASCII.GetBytes($command + "`n")
        $stream.Write($bytes, 0, $bytes.Length)
        Start-Sleep -Milliseconds $waitMs
    } finally { $client.Close() }
}

$ok = $true
# Stop the re-attach watcher started by connect-usb.ps1 first (otherwise it re-attaches).
$pidFile = Join-Path $logs 'usb_reattach_watcher.pid'
if (Test-Path $pidFile) {
    $wpid = Get-Content $pidFile -ErrorAction SilentlyContinue
    $wp = $null; if ($wpid) { $wp = Get-Process -Id $wpid -ErrorAction SilentlyContinue }
    if ($wp -and $wp.ProcessName -like 'python*') { Stop-Process -Id $wpid; Write-Host "Stopped the re-attach watcher (PID $wpid)." -ForegroundColor Green }
    Remove-Item $pidFile -ErrorAction SilentlyContinue
}
if (Test-Path $usbip) {
    $ports = (& $usbip port 2>&1 | Out-String)
    $found = [regex]::Matches($ports, 'Port (\d+):')
    if ($found.Count -eq 0) { Write-Host 'No USB/IP device attached.' -ForegroundColor Gray }
    foreach ($m in $found) {
        $n = $m.Groups[1].Value
        $out = (& $usbip detach -p $n 2>&1 | Out-String).Trim()
        if ($out -match 'success') { Write-Host "Detached port $n." -ForegroundColor Green }
        else { Write-Host "Detach of port $n failed: $out" -ForegroundColor Red; $ok = $false }
    }
} else {
    Write-Host "usbip-win2 not installed ($usbip missing)." -ForegroundColor Yellow
}

if ($StopVM) {
    $c = New-Object System.Net.Sockets.TcpClient
    $running = $false
    try { $c.Connect('127.0.0.1', $MonitorPort); $running = $true } catch { } finally { $c.Close() }
    if ($running) {
        $before = if (Test-Path $snapshot) { (Get-Item $snapshot).LastWriteTime } else { [DateTime]::MinValue }
        Write-Host 'Powering the VM off (saving its state)...' -ForegroundColor Cyan
        Invoke-Monitor 'pause' 1000
        Invoke-Monitor 'host RemoveHostMachineElement "usb"' 1000
        Invoke-Monitor ("Save @" + ($snapshot -replace '\\', '/')) 4000
        Invoke-Monitor 'quit' 1000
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
