<#
Connects the QEMU-emulated NumWorks N0120 to Windows as a USB device (through usbip-win2).

  .\connect-usb.ps1              start QEMU (with viewer) if needed, plug USB, attach busid 1-1, check dfu-util
  .\connect-usb.ps1 -Headless    same, without opening the Tk viewer
#>
param(
    [switch]$Headless,
    [string]$StateDir = "",
    [int]$FrontendPort = 4444,
    [int]$UsbIpPort = 3240,
    [int]$MonitorPort = 4445,
    [int]$BootTimeoutSec = 30
)
$ErrorActionPreference = 'Stop'
$qemuDir = $PSScriptRoot
$root = Split-Path -Parent $qemuDir
$emu = Join-Path $root 'emu'

. (Join-Path $emu 'usb-common.ps1')
$tools = Resolve-N0120Tools $root
$usbip = $tools.Usbip
$dfuUtil = $tools.DfuUtil
$py = $tools.Python
$logsDir = Join-Path $qemuDir 'logs'
New-Item -ItemType Directory -Force $logsDir | Out-Null
$pidFile = Join-Path $logsDir 'usb_reattach_watcher.pid'
Stop-UsbWatcher $pidFile $usbip | Out-Null

function Send-FrontendLine([int]$Port, [string]$Line) {
    $c = [System.Net.Sockets.TcpClient]::new()
    try {
        $c.Connect('127.0.0.1', $Port)
        $bytes = [System.Text.Encoding]::ASCII.GetBytes($Line + "`n")
        $c.GetStream().Write($bytes, 0, $bytes.Length)
    } finally {
        $c.Close()
    }
}

Write-Host '== 1/4 Prerequisites' -ForegroundColor Cyan
if (-not (Test-Path $usbip)) { throw "usbip-win2 not found at $usbip" }
$vhci = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -like 'USBip*Host Controller*' })
if (-not $vhci) { throw 'USBip virtual host controller not found (reinstall usbip-win2)' }
$vhciIds = @($vhci | ForEach-Object { $_.InstanceId })
Assert-NoRealCalculator $vhciIds

Write-Host '== 2/4 QEMU VM & USB/IP server' -ForegroundColor Cyan
if (-not (Test-TcpPort $FrontendPort)) {
    $startScript = Join-Path $qemuDir 'start.ps1'
    $args = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $startScript,
              '-FrontendPort', $FrontendPort, '-UsbIpPort', $UsbIpPort, '-MonitorPort', $MonitorPort, '-UsbPlugged')
    if ($Headless) { $args += '-NoViewer' }
    if ($StateDir) { $args += @('-StateDir', $StateDir) }
    Start-Process pwsh -ArgumentList $args -WindowStyle Hidden | Out-Null
}

$deadline = (Get-Date).AddSeconds($BootTimeoutSec)
while ((Get-Date) -lt $deadline) {
    if ((Test-TcpPort $FrontendPort) -and (Test-TcpPort $UsbIpPort)) { break }
    Start-Sleep -Milliseconds 150
}
if (-not (Test-TcpPort $FrontendPort) -or -not (Test-TcpPort $UsbIpPort)) {
    throw "QEMU did not open ports $FrontendPort/$UsbIpPort within ${BootTimeoutSec}s"
}

Write-Host '== 3/4 Plug virtual USB cable (U 1) & attach busid 1-1' -ForegroundColor Cyan
Send-FrontendLine $FrontendPort 'U 1'
Start-Sleep -Milliseconds 600

$attached = Get-UsbIpAttachedPorts $usbip $UsbIpPort '1-1'
foreach ($p in $attached) {
    Invoke-ExternalTool $usbip @('detach', '-p', "$p") 10 | Out-Null
}

$att = Invoke-ExternalTool $usbip @('attach', '-r', '127.0.0.1', '-b', '1-1') 15
if ($att.Code -ne 0) {
    throw "usbip attach failed ($($att.Code)): $($att.Out) $($att.Err)"
}

Write-Host '== 4/4 Verify Windows PnP & dfu-util' -ForegroundColor Cyan
$ok = $false
for ($i = 0; $i -lt 20; $i++) {
    $pnp = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -match 'VID_0483&PID_A291' })
    if ($pnp) { $ok = $true; break }
    Start-Sleep -Milliseconds 250
}
if (-not $ok) { throw 'Windows did not enumerate VID_0483&PID_A291 after usbip attach' }
if (Test-Path $dfuUtil) {
    $dfu = Invoke-ExternalTool $dfuUtil @('-l') 10
    Write-Host $dfu.Out
}
$watcher = Join-Path $emu 'usb_reattach_watcher.py'
$watcherLog = Join-Path $logsDir 'usb_reattach_watcher.log'
if ((Test-Path $py) -and (Test-Path $watcher)) {
    Start-Process -FilePath $py -ArgumentList @(
        "`"$watcher`"", '--qemu', '--frontend', "$FrontendPort", '--port', "$UsbIpPort",
        '--busid', '1-1', '--usbip', "`"$usbip`"", '--pidfile', "`"$pidFile`"",
        '--log', "`"$watcherLog`""
    ) -WindowStyle Hidden | Out-Null
}
Write-Host 'Connected QEMU N0120 via USB/IP (busid 1-1).' -ForegroundColor Green
