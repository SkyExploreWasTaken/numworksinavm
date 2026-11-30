<#
Detaches the QEMU-emulated NumWorks N0120 from Windows USB/IP and unplugs the virtual cable.

  .\disconnect-usb.ps1            detach usbip-win2 and send U 0
  .\disconnect-usb.ps1 -StopVM    also stop qemu-system-arm.exe
#>
param(
    [switch]$StopVM,
    [int]$FrontendPort = 4444,
    [int]$UsbIpPort = 3240
)
$ErrorActionPreference = 'Stop'
$qemuDir = $PSScriptRoot
$root = Split-Path -Parent $qemuDir
$emu = Join-Path $root 'emu'

. (Join-Path $emu 'usb-common.ps1')
$tools = Resolve-N0120Tools $root
$usbip = $tools.Usbip
$pidFile = Join-Path $qemuDir 'logs\usb_reattach_watcher.pid'
Stop-UsbWatcher $pidFile $usbip | Out-Null

if (Test-Path $usbip) {
    foreach ($p in (Get-UsbIpAttachedPorts $usbip $UsbIpPort '1-1')) {
        Invoke-ExternalTool $usbip @('detach', '-p', "$p") 10 | Out-Null
        Write-Host "Detached USB/IP port $p" -ForegroundColor Green
    }
}

if (Test-TcpPort $FrontendPort) {
    $c = [System.Net.Sockets.TcpClient]::new()
    try {
        $c.Connect('127.0.0.1', $FrontendPort)
        $bytes = [System.Text.Encoding]::ASCII.GetBytes("U 0`n")
        $c.GetStream().Write($bytes, 0, $bytes.Length)
        Write-Host 'Unplugged virtual USB cable (U 0)' -ForegroundColor Green
    } finally {
        $c.Close()
    }
}

if ($StopVM) {
    Get-Process qemu-system-arm -ErrorAction SilentlyContinue | Stop-Process -Force
    Write-Host 'Stopped QEMU N0120.' -ForegroundColor Yellow
}
