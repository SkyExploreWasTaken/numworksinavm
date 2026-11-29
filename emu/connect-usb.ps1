<#
Connects the emulated NumWorks N0120 to Windows as a USB device (through usbip-win2).

  .\connect-usb.ps1              start the VM (with its window) if needed, plug the virtual
                                 USB cable, attach it, check that Windows and dfu-util see it
  .\connect-usb.ps1 -Headless    same, but start the VM without its window
  connect-usb.cmd                double-click version

Order of operations (each step must succeed before the next one):
  1. prerequisites: usbip-win2 installed, its virtual host controller OK, the real calculator
     NOT plugged in (both report the same serial number)
  2. VM running: Renode monitor (127.0.0.1:4445) and USB/IP server (3240) answer
  3. virtual USB cable plugged (board PlugUsb), and the firmware's USB stack ready
     (usb1 UsbState: ready=True) - this is what was missing when attaching by hand
  4. usbip attach -r 127.0.0.1 -b 1-0 (a stale attachment is detached first)
  5. Windows lists VID_0483&PID_A291 and dfu-util -l shows both DFU alternate settings
Nothing here needs administrator rights. A transcript is written to emu\logs\connect-usb-*.log.
#>
param(
    [switch]$Headless,
    [string]$StateDir = "",
    [int]$MonitorPort = 4445,
    [int]$UsbIpPort = 3240,
    [int]$BootTimeoutSec = 120
)
$ErrorActionPreference = 'Stop'
$emu = $PSScriptRoot
$root = Split-Path -Parent $emu
$logs = Join-Path $emu 'logs'
New-Item -ItemType Directory -Force $logs | Out-Null
$log = Join-Path $logs ("connect-usb-{0:yyyyMMdd-HHmmss}.log" -f (Get-Date))
Start-Transcript -Path $log | Out-Null

$usbip = 'C:\Program Files\USBip\usbip.exe'
$dfuUtil = Join-Path $root 'tools\dfu-util\dfu-util-0.11-binaries\win64\dfu-util.exe'
$script:failed = $null

function Say([string]$msg, [string]$color = 'Gray') { Write-Host $msg -ForegroundColor $color }
function Step([string]$msg) { Write-Host ''; Write-Host "== $msg" -ForegroundColor Cyan }
function Ok([string]$msg) { Write-Host "   OK   $msg" -ForegroundColor Green }
function Warn([string]$msg) { Write-Host "   WARN $msg" -ForegroundColor Yellow }
function Fail([string]$step, [string]$msg) {
    Write-Host "   FAIL $msg" -ForegroundColor Red
    $script:failed = "$step - $msg"
    throw "STOP"
}

# Renode monitor over TCP (telnet). Returns the command output as text.
function Invoke-Monitor([string]$command, [int]$timeoutMs = 4000) {
    # Renode's monitor serves one client at a time; the viewer connects briefly for each
    # button, so a refused connection is retried for a few seconds before giving up.
    $client = $null
    for ($attempt = 1; $attempt -le 20; $attempt++) {
        $client = New-Object System.Net.Sockets.TcpClient
        try { $client.Connect('127.0.0.1', $MonitorPort); break }
        catch {
            $client.Close(); $client = $null
            if ($attempt -eq 20) { throw "Renode monitor on 127.0.0.1:$MonitorPort refused the connection 20 times: $($_.Exception.Message)" }
            Start-Sleep -Milliseconds 500
        }
    }
    try {
        $stream = $client.GetStream()
        $stream.ReadTimeout = 400
        $buf = New-Object byte[] 65536
        Start-Sleep -Milliseconds 300
        try { [void]$stream.Read($buf, 0, $buf.Length) } catch { }   # banner/negotiation
        $bytes = [Text.Encoding]::ASCII.GetBytes($command + "`n")
        $stream.Write($bytes, 0, $bytes.Length)
        $sb = New-Object Text.StringBuilder
        $deadline = [DateTime]::Now.AddMilliseconds($timeoutMs)
        while ([DateTime]::Now -lt $deadline) {
            try {
                $n = $stream.Read($buf, 0, $buf.Length)
                if ($n -le 0) { break }
                [void]$sb.Append([Text.Encoding]::ASCII.GetString($buf, 0, $n))
                if ($sb.ToString() -match '\((n0120|monitor)\)\s*\S*\s*$' -and $sb.Length -gt $command.Length + 5) { break }
            } catch { if ($sb.Length -gt 0) { break } }
        }
        return ($sb.ToString() -replace '\x1b\[[0-9;]*m', '' -replace '[^\x20-\x7E\r\n]', '')
    } finally { $client.Close() }
}

function Test-Port([int]$port) {
    $c = New-Object System.Net.Sockets.TcpClient
    try { $iar = $c.BeginConnect('127.0.0.1', $port, $null, $null); $ok = $iar.AsyncWaitHandle.WaitOne(1000) -and $c.Connected; return $ok }
    catch { return $false } finally { $c.Close() }
}

# Runs a program with a time limit; returns @{Code; Out}.
function Invoke-Tool([string]$exe, [string[]]$arguments, [int]$timeoutSec = 60) {
    $psi = New-Object Diagnostics.ProcessStartInfo
    $psi.FileName = $exe
    $psi.Arguments = ($arguments | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }) -join ' '
    $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
    $p = [Diagnostics.Process]::Start($psi)
    $outTask = $p.StandardOutput.ReadToEndAsync(); $errTask = $p.StandardError.ReadToEndAsync()
    if (-not $p.WaitForExit($timeoutSec * 1000)) { try { $p.Kill() } catch { }; return @{ Code = -1; Out = "timed out after $timeoutSec s" } }
    return @{ Code = $p.ExitCode; Out = ($outTask.Result + $errTask.Result).Trim() }
}

# Is this PnP device below the usbip-win2 virtual host controller?
function Test-IsVirtual($instanceId, $vhciIds) {
    $id = $instanceId
    for ($i = 0; $i -lt 6 -and $id; $i++) {
        if ($vhciIds -contains $id) { return $true }
        try { $id = (Get-PnpDeviceProperty -InstanceId $id -KeyName 'DEVPKEY_Device_Parent' -ErrorAction Stop).Data } catch { return $false }
    }
    return $false
}

$result = 'FAIL'
try {
    # ---------------------------------------------------------------------------------------
    Step '1/5 Prerequisites'
    if (-not (Test-Path $usbip)) { Fail 'prerequisites' "usbip-win2 is not installed ($usbip missing)" }
    $ver = (Invoke-Tool $usbip @('--version') 10).Out
    Ok "usbip-win2 $ver"
    $vhci = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -like 'USBip*Host Controller*' })
    if (-not $vhci) { Fail 'prerequisites' 'the USBip virtual host controller is not present (reinstall usbip-win2)' }
    if ($vhci | Where-Object { $_.Status -ne 'OK' }) { Fail 'prerequisites' "the USBip host controller is not OK: $($vhci.Status -join ',')" }
    Ok "virtual host controller: $($vhci[0].FriendlyName) ($($vhci[0].InstanceId))"
    $vhciIds = @($vhci | ForEach-Object { $_.InstanceId })
    if (Get-Command Get-NetFirewallRule -ErrorAction SilentlyContinue) {
        $rule = Get-NetFirewallRule -DisplayName 'Renode USB/IP + monitor (block inbound)' -ErrorAction SilentlyContinue
        if ($rule -and $rule.Enabled -eq 'True') { Ok 'firewall rule blocking Renode ports from the network is enabled' }
        else { Warn 'firewall rule "Renode USB/IP + monitor (block inbound)" not found: Renode ports 3240/4445 are reachable from the network (see NOTES.md)' }
    }
    $real = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -match 'VID_0483&PID_(A291|DF11)' } |
        Where-Object { -not (Test-IsVirtual $_.InstanceId $vhciIds) })
    if ($real) {
        Fail 'prerequisites' ("a real NumWorks/STM32 DFU device is plugged in ($($real[0].FriendlyName), $($real[0].InstanceId)). " +
            'Unplug the real calculator (it has the same serial number as the VM), then run this again.')
    }
    Ok 'no real calculator plugged in'

    # ---------------------------------------------------------------------------------------
    Step '2/5 Virtual calculator (Renode)'
    $running = Test-Port $MonitorPort
    if ($running) {
        $count = Invoke-Monitor 'emulation MachinesCount'
        if ($count -notmatch '(?m)^\s*1\s*$') {
            $owner = $null
            try { $owner = (Get-NetTCPConnection -LocalPort $MonitorPort -State Listen -ErrorAction Stop | Select-Object -First 1).OwningProcess } catch { }
            $who = if ($owner) { "renode.exe, PID $owner" } else { 'a renode.exe process' }
            Fail 'start VM' ("A Renode is listening on port $MonitorPort but has no calculator loaded ($who; for example stuck loading a snapshot). " +
                "Close it (Task Manager > Details > $who > End task), then run this script again.")
        }
        Ok "VM already running (monitor on 127.0.0.1:$MonitorPort)"
    } else {
        $startArgs = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $emu 'start.ps1'))
        if ($StateDir) { $startArgs += @('-StateDir', $StateDir) }
        $shell = (Get-Process -Id $PID).Path
        if ($Headless) {
            Say '   starting the VM without its window...'
            & $shell @($startArgs + '-NoViewer')
        } else {
            Say '   starting the VM (its window opens; keep it open while you use USB)...'
            Start-Process -FilePath $shell -ArgumentList $startArgs -WindowStyle Minimized | Out-Null
        }
        $deadline = (Get-Date).AddSeconds(60)
        while (-not (Test-Port $MonitorPort)) {
            if ((Get-Date) -gt $deadline) { Fail 'start VM' "Renode monitor did not open on port $MonitorPort (see $logs\renode_stdout.txt, session.log)" }
            Start-Sleep -Milliseconds 500
        }
        Ok 'Renode started'
    }
    $deadline = (Get-Date).AddSeconds(30)
    while (-not (Test-Port $UsbIpPort)) {
        if ((Get-Date) -gt $deadline) { Fail 'start VM' "USB/IP server not listening on 127.0.0.1:$UsbIpPort (was the VM started with start.ps1?)" }
        Start-Sleep -Milliseconds 500
    }
    Ok "USB/IP server listening on 127.0.0.1:$UsbIpPort"

    # ---------------------------------------------------------------------------------------
    Step '3/5 Virtual USB cable and firmware USB stack'
    $plugged = Invoke-Monitor 'board UsbPlugged'
    if ($plugged -match 'True') { Ok 'virtual USB cable already plugged in' }
    else {
        [void](Invoke-Monitor 'board PlugUsb')
        Ok 'virtual USB cable plugged in (the calculator should show "THE CALCULATOR IS CONNECTED")'
    }
    Say "   waiting for the firmware to enable USB (cold boot takes ~10 s, timeout $BootTimeoutSec s)..."
    $deadline = (Get-Date).AddSeconds($BootTimeoutSec)
    $state = ''
    while ($true) {
        $state = Invoke-Monitor 'usb1 UsbState'
        if ($state -match 'softDisconnect=False' -and ($state -match 'ready=True' -or $state -match 'hostAttached=False')) { break }
        if ((Get-Date) -gt $deadline) {
            Fail 'firmware USB' ("the firmware did not connect its USB device in time (usb1: " + (($state -split "`n" | Select-String 'hostAttached').Line) +
                "). Is the calculator on a screen that allows USB (not in an exam/locked state)? Screenshot: run 'lcd SaveScreenshot @x.png' in the monitor.")
        }
        Start-Sleep -Seconds 1
    }
    Ok 'firmware USB stack connected (soft-connect done)'

    # ---------------------------------------------------------------------------------------
    Step '4/5 Attach to Windows (usbip attach)'
    $ports = (Invoke-Tool $usbip @('port') 20).Out
    if ($ports -match 'Port (\d+):') {
        foreach ($m in [regex]::Matches($ports, 'Port (\d+):')) {
            $n = [int]$m.Groups[1].Value
            Say "   detaching stale attachment on port $n"
            [void](Invoke-Tool $usbip @('detach', '-p', "$n") 20)
        }
        Start-Sleep -Seconds 2
    }
    $attached = $false
    for ($try = 1; $try -le 3 -and -not $attached; $try++) {
        $r = Invoke-Tool $usbip @('attach', '-r', '127.0.0.1', '-b', '1-0') 90
        if ($r.Out -match 'successfully attached') { $attached = $true; Ok $r.Out; break }
        Warn "attempt $try failed: $($r.Out)"
        if ($r.Out -match 'denied|elevat|administrator|privilege') {
            Warn 'usbip asks for administrator rights: a UAC prompt will appear, click Yes'
            $p = Start-Process -FilePath $usbip -ArgumentList 'attach -r 127.0.0.1 -b 1-0' -Verb RunAs -PassThru -Wait
            if ($p.ExitCode -eq 0) { $attached = $true; Ok 'attached (elevated)'; break }
        }
        Start-Sleep -Seconds 3
    }
    if (-not $attached) { Fail 'attach' 'usbip attach failed 3 times (see the messages above)' }

    # ---------------------------------------------------------------------------------------
    Step '5/5 Check what Windows sees'
    $dev = $null
    $deadline = (Get-Date).AddSeconds(30)
    while (-not $dev) {
        $dev = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -match 'VID_0483&PID_A291' -and $_.Status -eq 'OK' } | Select-Object -First 1
        if (-not $dev -and (Get-Date) -gt $deadline) { Fail 'Windows device' 'Windows did not list VID_0483&PID_A291 with status OK within 30 s' }
        if (-not $dev) { Start-Sleep -Seconds 1 }
    }
    Ok "Windows: $($dev.FriendlyName) [$($dev.InstanceId)] status $($dev.Status)"
    if (Test-Path $dfuUtil) {
        $l = (Invoke-Tool $dfuUtil @('-l') 60).Out
        $alts = @($l -split "`n" | Where-Object { $_ -match 'Found DFU: \[0483:a291\]' })
        $alts | ForEach-Object { Say ("   " + $_.Trim()) }
        if (($l -match '@Flash/0x90') -and ($l -match '@SRAM/0x24000000')) {
            Ok 'dfu-util sees both DFU alternate settings (Flash and SRAM)'
        }
        elseif ($l -match 'LIBUSB_ERROR_NOT_SUPPORTED|Cannot open DFU device') {
            Warn 'dfu-util cannot access DFU interface (LIBUSB_ERROR_NOT_SUPPORTED)'
            Say '   This can happen if Windows installed a generic driver that blocks libusb from the DFU interface.'
            Say '   Fix: run Zadig (https://zadig.akeo.ie/), select "NumWorks Calculator",'
            Say '   choose "WinUSB" or "libusbK" driver, and click "Install Driver".'
            Say '   Then run connect-usb.cmd again.'
            Fail 'dfu-util' "dfu-util -l failed: $l"
        }
        else { Fail 'dfu-util' "dfu-util -l does not show both alternate settings:`n$l" }
    } else { Warn "dfu-util not found at $dfuUtil, skipped" }
    # Re-attach watcher: when the calculator resets itself (end of an update, ...) it leaves the
    # bus and usbip-win2 would only re-attach after ~30 s; the watcher does it within ~1 s.
    $pidFile = Join-Path $logs 'usb_reattach_watcher.pid'
    if (Test-Path $pidFile) {
        $old = Get-Content $pidFile -ErrorAction SilentlyContinue
        $alive = $null; if ($old) { $alive = Get-Process -Id $old -ErrorAction SilentlyContinue }
        if ($alive) { Ok "re-attach watcher already running (PID $old)" }
    }
    if (-not $alive) {
        $py = Join-Path $root '.venv\Scripts\python.exe'
        # The watcher writes its own PID (the venv's python.exe is a launcher with another PID).
        Remove-Item $pidFile -ErrorAction SilentlyContinue
        $null = Start-Process -FilePath $py -ArgumentList @((Join-Path $emu 'usb_reattach_watcher.py'), '--port', "$UsbIpPort", '--log', (Join-Path $logs 'usb_reattach_watcher.log'), '--pidfile', $pidFile) -WindowStyle Hidden -PassThru
        for ($i = 0; $i -lt 40 -and -not (Test-Path $pidFile); $i++) { Start-Sleep -Milliseconds 250 }
        Ok "re-attach watcher started (PID $(Get-Content $pidFile -ErrorAction SilentlyContinue), log $logs\usb_reattach_watcher.log)"
    }
    $result = 'PASS'
} catch {
    if ($_.Exception.Message -ne 'STOP') { $script:failed = "unexpected error: $($_.Exception.Message) at line $($_.InvocationInfo.ScriptLineNumber)" }
}

Write-Host ''
if ($result -eq 'PASS') {
    Write-Host 'PASS - the virtual calculator is connected to Windows over USB.' -ForegroundColor Green
    Write-Host '       Use it like the real one (dfu-util, NumWorks online tools in Chrome/Edge).'
    Write-Host '       To disconnect: disconnect-usb.cmd (or .\disconnect-usb.ps1 [-StopVM]).'
} else {
    Write-Host "FAIL - $script:failed" -ForegroundColor Red
    Write-Host "       Logs: $log ; $logs\session.log ; $logs\renode_stdout.txt"
}
Stop-Transcript | Out-Null
if ($result -ne 'PASS') { exit 1 }