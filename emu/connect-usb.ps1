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

. (Join-Path $emu 'usb-common.ps1')
$tools = Resolve-N0120Tools $root
$usbip = $tools.Usbip
$dfuUtil = $tools.DfuUtil
$py = $tools.Python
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

$result = 'FAIL'
try {
    # ---------------------------------------------------------------------------------------
    Step '1/5 Prerequisites'
    if (-not (Test-Path $usbip)) { Fail 'prerequisites' "usbip-win2 is not installed ($usbip missing)" }
    $ver = (Invoke-ExternalTool $usbip @('--version') 10).Out
    Ok "usbip-win2 $ver"
    $vhci = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -like 'USBip*Host Controller*' })
    if (-not $vhci) { Fail 'prerequisites' 'the USBip virtual host controller is not present (reinstall usbip-win2)' }
    if ($vhci | Where-Object { $_.Status -ne 'OK' }) { Fail 'prerequisites' "the USBip host controller is not OK: $($vhci.Status -join ',')" }
    Ok "virtual host controller: $($vhci[0].FriendlyName) ($($vhci[0].InstanceId))"
    $vhciIds = @($vhci | ForEach-Object { $_.InstanceId })
    if (Get-Command Get-NetFirewallRule -ErrorAction SilentlyContinue) {
        $rule = Get-NetFirewallRule -DisplayName 'Renode USB/IP + monitor (block inbound)' -ErrorAction SilentlyContinue
        if ($rule -and $rule.Enabled -eq 'True') {
            $pf = Get-NetFirewallPortFilter -AssociatedNetFirewallRule $rule -ErrorAction SilentlyContinue
            $portsCovered = @($pf.LocalPort)
            $missing = @("$UsbIpPort", "$MonitorPort" | Where-Object { $portsCovered -and ($portsCovered -notcontains $_) -and ($portsCovered -notcontains 'Any') })
            if ($missing) {
                Warn "firewall rule 'Renode USB/IP + monitor (block inbound)' is enabled, but does not cover port(s): $($missing -join ', ') (actual ports: $UsbIpPort/$MonitorPort)"
            } else {
                Ok "firewall rule blocking Renode ports ($UsbIpPort/$MonitorPort) from the network is enabled"
            }
        } else {
            Warn "firewall rule 'Renode USB/IP + monitor (block inbound)' not found: Renode ports $UsbIpPort/$MonitorPort are reachable from the network (see NOTES.md)"
        }
    }
    try {
        Assert-NoRealCalculator $vhciIds
    } catch {
        Fail 'prerequisites' $_.Exception.Message
    }
    Ok 'no real calculator plugged in'

    # ---------------------------------------------------------------------------------------
    Step '2/5 Virtual calculator (Renode)'
    $running = Test-TcpPort $MonitorPort
    if ($running) {
        $count = Invoke-Monitor 'emulation MachinesCount' $MonitorPort
        if ($count -notmatch '(?m)^\s*1\s*$') {
            $owner = $null
            try { $owner = (Get-NetTCPConnection -LocalPort $MonitorPort -State Listen -ErrorAction Stop | Select-Object -First 1).OwningProcess } catch { }
            $who = if ($owner) { "renode.exe, PID $owner" } else { 'a renode.exe process' }
            Fail 'start VM' ("A Renode is listening on port $MonitorPort but has no calculator loaded ($who; for example stuck loading a snapshot). " +
                "Close it (Task Manager > Details > $who > End task), then run this script again.")
        }
        Ok "VM already running (monitor on 127.0.0.1:$MonitorPort)"
    } else {
        $startArgs = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $emu 'start.ps1'),
            '-MonitorPort', "$MonitorPort", '-UsbIpPort', "$UsbIpPort")
        if ($StateDir) { $startArgs += @('-StateDir', $StateDir) }
        $shell = (Get-Process -Id $PID).Path
        if ($Headless) {
            Say '   starting the VM without its window...'
            & $shell @($startArgs + '-NoViewer')
            if ($LASTEXITCODE -ne 0) { Fail 'start VM' "start.ps1 failed with exit code $LASTEXITCODE" }
        } else {
            Say '   starting the VM (its window opens; keep it open while you use USB)...'
            Start-Process -FilePath $shell -ArgumentList $startArgs -WindowStyle Minimized | Out-Null
        }
        $deadline = (Get-Date).AddSeconds(60)
        while (-not (Test-TcpPort $MonitorPort)) {
            if ((Get-Date) -gt $deadline) { Fail 'start VM' "Renode monitor did not open on port $MonitorPort (see $logs\renode_stdout.txt, session.log)" }
            Start-Sleep -Milliseconds 500
        }
        Ok 'Renode started'
    }
    $deadline = (Get-Date).AddSeconds(30)
    while (-not (Test-TcpPort $UsbIpPort)) {
        if ((Get-Date) -gt $deadline) { Fail 'start VM' "USB/IP server not listening on 127.0.0.1:$UsbIpPort (was the VM started with start.ps1?)" }
        Start-Sleep -Milliseconds 500
    }
    Ok "USB/IP server listening on 127.0.0.1:$UsbIpPort"

    # ---------------------------------------------------------------------------------------
    Step '3/5 Virtual USB cable and firmware USB stack'
    $plugged = Invoke-Monitor 'board UsbPlugged' $MonitorPort
    if ($plugged -match 'True') { Ok 'virtual USB cable already plugged in' }
    else {
        [void](Invoke-Monitor 'board PlugUsb' $MonitorPort)
        Ok 'virtual USB cable plugged in (the calculator should show "THE CALCULATOR IS CONNECTED")'
    }
    Say "   waiting for the firmware to enable USB (cold boot takes ~10 s, timeout $BootTimeoutSec s)..."
    $deadline = (Get-Date).AddSeconds($BootTimeoutSec)
    $state = ''
    while ($true) {
        $state = Invoke-Monitor 'usb1 UsbState' $MonitorPort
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
    $pidFile = Join-Path $logs 'usb_reattach_watcher.pid'
    if (Stop-UsbWatcher $pidFile $usbip) {
        Say '   stopped existing re-attach watcher before detaching stale port(s)'
    }
    $targetPorts = @(Get-UsbIpAttachedPorts $usbip $UsbIpPort '1-0')
    if ($targetPorts.Count -gt 0) {
        foreach ($n in $targetPorts) {
            Say "   detaching stale attachment for 127.0.0.1:$UsbIpPort/1-0 on port $n"
            [void](Invoke-ExternalTool $usbip @('detach', '-p', "$n") 20)
        }
        Start-Sleep -Seconds 2
    }
    $attached = $false
    for ($try = 1; $try -le 3 -and -not $attached; $try++) {
        $r = Invoke-ExternalTool $usbip @('-t', "$UsbIpPort", 'attach', '-r', '127.0.0.1', '-b', '1-0') 90
        if ($r.Out -match 'successfully attached') { $attached = $true; Ok $r.Out; break }
        Warn "attempt $try failed: $($r.Out)"
        if ($r.Out -match 'denied|elevat|administrator|privilege') {
            Warn 'usbip asks for administrator rights: a UAC prompt will appear, click Yes'
            $p = Start-Process -FilePath $usbip -ArgumentList "-t $UsbIpPort attach -r 127.0.0.1 -b 1-0" -Verb RunAs -PassThru -Wait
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
        $l = (Invoke-ExternalTool $dfuUtil @('-l') 60).Out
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
    $alive = $null
    if (Test-Path $pidFile) {
        $oldRaw = (Get-Content $pidFile -ErrorAction SilentlyContinue | Select-Object -First 1)
        $oldPid = 0
        if ($oldRaw -and [int]::TryParse($oldRaw.Trim(), [ref]$oldPid) -and $oldPid -gt 0) {
            $proc = Get-Process -Id $oldPid -ErrorAction SilentlyContinue
            if ($proc -and $proc.ProcessName -like 'python*') { $alive = $proc }
        }
        if ($alive) { Ok "re-attach watcher already running (PID $($alive.Id))" }
    }
    if (-not $alive) {
        if (-not (Test-Path $py)) { Fail 'watcher' "Python not found at $py" }
        # The watcher writes its own PID (the venv's python.exe is a launcher with another PID).
        Remove-Item $pidFile -ErrorAction SilentlyContinue
        $watcherLog = Join-Path $logs 'usb_reattach_watcher.log'
        $watcherArgs = @(
            (Join-Path $emu 'usb_reattach_watcher.py'),
            '--port', "$UsbIpPort",
            '--monitor', "$MonitorPort",
            '--usbip', $usbip,
            '--log', $watcherLog,
            '--pidfile', $pidFile
        ) | ForEach-Object { if ($_ -match '\s') { "`"$_`"" } else { $_ } }
        $null = Start-Process -FilePath $py -ArgumentList $watcherArgs -WindowStyle Hidden -PassThru
        for ($i = 0; $i -lt 40 -and -not (Test-Path $pidFile); $i++) { Start-Sleep -Milliseconds 250 }
        $newPidRaw = if (Test-Path $pidFile) { (Get-Content $pidFile -ErrorAction SilentlyContinue | Select-Object -First 1) } else { $null }
        $newPid = 0
        $watcherProc = if ($newPidRaw -and [int]::TryParse($newPidRaw.Trim(), [ref]$newPid)) { Get-Process -Id $newPid -ErrorAction SilentlyContinue } else { $null }
        if (-not $watcherProc -or $watcherProc.ProcessName -notlike 'python*') {
            Fail 'watcher' "re-attach watcher failed to start (pidfile $pidFile missing or process exited; see $watcherLog)"
        }
        Ok "re-attach watcher started (PID $newPid, log $watcherLog)"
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
